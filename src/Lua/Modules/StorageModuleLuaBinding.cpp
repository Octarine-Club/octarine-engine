#include "Lua/Modules/StorageModuleLuaBinding.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "Crypto/KeyDerivation.h"
#include "General/FileSandbox.h"
#include "General/Logger.h"
#include "General/SaveEnvelope.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/LuaSchemaRegistry.h"
#include "Lua/LuaTableSerializer.h"

namespace {

constexpr int kFallbackInstructionLimit = 2'000'000;
constexpr std::size_t kFallbackAllocLimitBytes = 64ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaxPlainTableBytes = 32ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaxCopySaveBytes = 64ULL * 1024ULL * 1024ULL;
constexpr std::int64_t kMaxConfigurableSaveBytes = 256LL * 1024LL * 1024LL;

class ScopedLuaInstructionLimit {
 public:
  ScopedLuaInstructionLimit(lua_State* L, int maxInstructions) noexcept
      : L_(L), oldHook_(lua_gethook(L)), oldMask_(lua_gethookmask(L)), oldCount_(lua_gethookcount(L)) {
    lua_sethook(L_, &HookCallback, LUA_MASKCOUNT, maxInstructions);
  }
  ~ScopedLuaInstructionLimit() { lua_sethook(L_, oldHook_, oldMask_, oldCount_); }

  ScopedLuaInstructionLimit(const ScopedLuaInstructionLimit&) = delete;
  ScopedLuaInstructionLimit& operator=(const ScopedLuaInstructionLimit&) = delete;
  ScopedLuaInstructionLimit(ScopedLuaInstructionLimit&&) = delete;
  ScopedLuaInstructionLimit& operator=(ScopedLuaInstructionLimit&&) = delete;

 private:
  static void HookCallback(lua_State* L, lua_Debug* /*ar*/) { luaL_error(L, "script instruction limit exceeded"); }

  lua_State* L_;
  lua_Hook oldHook_;
  int oldMask_;
  int oldCount_;
};

class ScopedStringMetatableSuppress {
 public:
  explicit ScopedStringMetatableSuppress(lua_State* L) noexcept : L_(L) {
    lua_pushliteral(L_, "");
    if (lua_getmetatable(L_, -1) != 0) {
      savedRef_ = luaL_ref(L_, LUA_REGISTRYINDEX);
      lua_pushnil(L_);
      lua_setmetatable(L_, -2);
    }
    lua_pop(L_, 1);
  }

  ~ScopedStringMetatableSuppress() {
    if (savedRef_ != LUA_NOREF) {
      lua_pushliteral(L_, "");
      lua_rawgeti(L_, LUA_REGISTRYINDEX, savedRef_);
      lua_setmetatable(L_, -2);
      lua_pop(L_, 1);
      luaL_unref(L_, LUA_REGISTRYINDEX, savedRef_);
    }
  }

  ScopedStringMetatableSuppress(const ScopedStringMetatableSuppress&) = delete;
  ScopedStringMetatableSuppress& operator=(const ScopedStringMetatableSuppress&) = delete;
  ScopedStringMetatableSuppress(ScopedStringMetatableSuppress&&) = delete;
  ScopedStringMetatableSuppress& operator=(ScopedStringMetatableSuppress&&) = delete;

 private:
  lua_State* L_;
  int savedRef_{LUA_NOREF};
};

struct AllocLimitState {
  lua_Alloc origFn{nullptr};
  void* origUd{nullptr};
  std::size_t netAllocated{0};
  std::size_t limit{0};
};

void* LimitedLuaAlloc(void* ud, void* ptr, std::size_t osize, std::size_t nsize) {
  auto* st = static_cast<AllocLimitState*>(ud);
  if (nsize == 0) {
    if (ptr != nullptr && st->netAllocated >= osize) {
      st->netAllocated -= osize;
    }
    return st->origFn(st->origUd, ptr, osize, 0);
  }
  const std::size_t oldSize = (ptr != nullptr) ? osize : 0;
  if (nsize > oldSize) {
    const std::size_t delta = nsize - oldSize;
    if (delta > st->limit || st->netAllocated + delta > st->limit) {
      return nullptr;
    }
  }
  void* res = st->origFn(st->origUd, ptr, osize, nsize);
  if (res != nullptr) {
    if (nsize >= oldSize) {
      st->netAllocated += (nsize - oldSize);
    } else if (st->netAllocated >= (oldSize - nsize)) {
      st->netAllocated -= (oldSize - nsize);
    }
  }
  return res;
}

class ScopedLuaAllocLimit {
 public:
  ScopedLuaAllocLimit(lua_State* L, std::size_t limitBytes) noexcept : L_(L) {
    state_.origFn = lua_getallocf(L_, &state_.origUd);
    state_.limit = limitBytes;
    if (state_.origFn != nullptr) {
      lua_setallocf(L_, &LimitedLuaAlloc, &state_);
    }
  }

  ~ScopedLuaAllocLimit() {
    if (state_.origFn != nullptr) {
      lua_setallocf(L_, state_.origFn, state_.origUd);
    }
  }

  ScopedLuaAllocLimit(const ScopedLuaAllocLimit&) = delete;
  ScopedLuaAllocLimit& operator=(const ScopedLuaAllocLimit&) = delete;
  ScopedLuaAllocLimit(ScopedLuaAllocLimit&&) = delete;
  ScopedLuaAllocLimit& operator=(ScopedLuaAllocLimit&&) = delete;

 private:
  lua_State* L_;
  AllocLimitState state_{};
};

std::string ResolveStoragePath(LuaBindingContext& ctx, const std::string& relativePath, const char* op) {
  const std::string root = ctx.GetSaveDataPath();
  if (root.empty()) {
    Logger::Error(std::string("storage.") + op + ": no save-data root available");
    return {};
  }
  std::string fullPath = file_sandbox::Resolve(root, relativePath);
  if (fullPath.empty()) {
    Logger::Error(std::string("storage.") + op + ": path rejected: " + relativePath);
  }
  return fullPath;
}

bool GetBoolOpt(const sol::optional<sol::table>& opts, const char* key, bool defaultVal) {
  if (!opts.has_value()) return defaultVal;
  const sol::object obj = (*opts)[key];
  return obj.get_type() == sol::type::boolean ? obj.as<bool>() : defaultVal;
}

bool TryLuaNumberToInt64(const sol::object& obj, std::int64_t& out) noexcept {
  if (obj.get_type() != sol::type::number) return false;
  lua_State* L = obj.lua_state();
  obj.push(L);
  if (lua_isinteger(L, -1) != 0) {
    out = static_cast<std::int64_t>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    return true;
  }
  const auto d = static_cast<double>(lua_tonumber(L, -1));
  lua_pop(L, 1);
  // Check IEEE-754 exponent bits directly rather than std::isfinite (-ffast-math safe).
  std::uint64_t bits = 0;
  std::memcpy(&bits, &d, sizeof(bits));
  constexpr std::uint64_t kExpMask = 0x7ff0000000000000ULL;
  if ((bits & kExpMask) == kExpMask) return false;
  constexpr double kMinInt64 = -9223372036854775808.0;
  constexpr double kMaxInt64Exclusive = 9223372036854775808.0;
  if (d < kMinInt64 || d >= kMaxInt64Exclusive) return false;
  out = static_cast<std::int64_t>(d);
  return true;
}

std::int64_t GetIntOpt(const sol::optional<sol::table>& opts, const char* key, std::int64_t defaultVal) {
  if (!opts.has_value()) return defaultVal;
  std::int64_t parsed = defaultVal;
  return TryLuaNumberToInt64((*opts)[key], parsed) ? parsed : defaultVal;
}

std::string GetStringOpt(const sol::optional<sol::table>& opts, const char* key, std::string defaultVal) {
  if (!opts.has_value()) return defaultVal;
  const sol::object obj = (*opts)[key];
  return obj.get_type() == sol::type::string ? obj.as<std::string>() : defaultVal;
}

std::optional<std::array<std::uint8_t, 32>> GetKeyOpt(const sol::optional<sol::table>& opts) {
  if (!opts.has_value()) return std::nullopt;
  const sol::object obj = (*opts)["key"];
  if (obj.get_type() == sol::type::string) {
    return octarine::crypto::DeriveKey256(obj.as<std::string>());
  }
  return std::nullopt;
}

bool ReadFileCapped(const std::filesystem::path& path, std::size_t maxBytes, std::string& outBytes,
                    std::string& outCode, std::string& outMsg) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    outCode = "not_found";
    outMsg = "file does not exist";
    return false;
  }
  if (std::filesystem::is_directory(path, ec)) {
    outCode = "io_error";
    outMsg = "path is a directory";
    return false;
  }
  const auto sz = std::filesystem::file_size(path, ec);
  if (ec) {
    outCode = "io_error";
    outMsg = "cannot stat file: " + ec.message();
    return false;
  }
  if (sz > maxBytes) {
    outCode = "too_large";
    outMsg = "save file exceeds maximum size limit";
    return false;
  }
  std::ifstream file(path, std::ios::binary);
  if (!file.is_open()) {
    outCode = "io_error";
    outMsg = "failed to open file";
    return false;
  }
  std::ostringstream buffer;
  buffer << file.rdbuf();
  if (file.bad()) {
    outCode = "io_error";
    outMsg = "failed reading file";
    return false;
  }
  outBytes = buffer.str();
  return true;
}

bool ReadLuaTableFallbackSandbox(lua_State* L, std::string_view text, const std::string& chunkName,
                                 sol::table& outTable, std::string& outCode, std::string& outMsg) {
  if (text.size() > kMaxPlainTableBytes) {
    outCode = "too_large";
    outMsg = "plain Lua table exceeds max byte limit";
    return false;
  }
  sol::state_view lua(L);
  ScopedStringMetatableSuppress strMtGuard(L);
  // Create the sandbox environment before installing the allocator cap so unprotected Lua C API
  // allocations cannot panic with LUA_ERRMEM if the chunk exhausts the budget.
  sol::environment env(lua, sol::create);

  sol::load_result chunk = [&]() {
    ScopedLuaAllocLimit allocGuard(L, kFallbackAllocLimitBytes);
    return lua.load(text, chunkName, sol::load_mode::text);
  }();
  if (!chunk.valid()) {
    const sol::error err = chunk;
    outCode = "corrupt";
    outMsg = err.what();
    return false;
  }

  auto fn = chunk.get<sol::protected_function>();
  sol::set_environment(env, fn);

  sol::protected_function_result result = [&]() {
    ScopedLuaAllocLimit allocGuard(L, kFallbackAllocLimitBytes);
    ScopedLuaInstructionLimit instrGuard(L, kFallbackInstructionLimit);
    return fn();
  }();

  if (!result.valid()) {
    const sol::error err = result;
    outMsg = err.what();
    outCode = (outMsg.find("instruction limit") != std::string::npos) ? "timeout" : "corrupt";
    return false;
  }
  const auto value = result.get<sol::object>();
  if (value.get_type() != sol::type::table) {
    outCode = "corrupt";
    outMsg = "file did not return a table";
    return false;
  }
  outTable = value.as<sol::table>();
  return true;
}

bool ReadLuaTableFromText(sol::state_view& lua, std::string_view text, const std::string& chunkName,
                          sol::table& outTable, std::string& outCode, std::string& outMsg) {
  std::string fastErr;
  if (lua_table_serializer::Deserialize(lua, text, outTable, &fastErr)) {
    return true;
  }
  return ReadLuaTableFallbackSandbox(lua.lua_state(), text, chunkName, outTable, outCode, outMsg);
}

bool Write(LuaBindingContext& ctx, const std::string& relativePath, const std::string& contents) {
  const std::string fullPath = ResolveStoragePath(ctx, relativePath, "write");
  if (fullPath.empty()) return false;
  return file_sandbox::WriteFileAtomic(fullPath, contents);
}

sol::optional<std::string> Read(LuaBindingContext& ctx, const std::string& relativePath) {
  const std::string fullPath = ResolveStoragePath(ctx, relativePath, "read");
  if (fullPath.empty()) return sol::nullopt;
  std::ifstream file(fullPath, std::ios::binary);
  if (!file.is_open()) return sol::nullopt;
  std::ostringstream buffer;
  buffer << file.rdbuf();
  return buffer.str();
}

bool Exists(LuaBindingContext& ctx, const std::string& relativePath) {
  const std::string fullPath = ResolveStoragePath(ctx, relativePath, "exists");
  if (fullPath.empty()) return false;
  std::error_code ec;
  return std::filesystem::exists(fullPath, ec);
}

bool Remove(LuaBindingContext& ctx, const std::string& relativePath) {
  const std::string fullPath = ResolveStoragePath(ctx, relativePath, "remove");
  if (fullPath.empty()) return false;
  std::error_code ec;
  return std::filesystem::remove(fullPath, ec);
}

bool WriteTable(LuaBindingContext& ctx, const std::string& relativePath, const sol::table& value) {
  const std::string fullPath = ResolveStoragePath(ctx, relativePath, "write_table");
  if (fullPath.empty()) return false;
  std::string text = "return ";
  std::string error;
  if (!lua_table_serializer::Serialize(value, text, &error)) {
    Logger::Error("storage.write_table: " + relativePath + ": " + error);
    return false;
  }
  text += '\n';
  return file_sandbox::WriteFileAtomic(fullPath, text);
}

sol::optional<sol::table> ReadTable(LuaBindingContext& ctx, const std::string& relativePath, sol::this_state s) {
  try {
    const std::string fullPath = ResolveStoragePath(ctx, relativePath, "read_table");
    if (fullPath.empty()) return sol::nullopt;
    std::string text;
    std::string code;
    std::string errMsg;
    if (!ReadFileCapped(fullPath, kMaxPlainTableBytes, text, code, errMsg)) {
      if (code != "not_found") {
        Logger::Error("storage.read_table: " + relativePath + ": " + errMsg);
      }
      return sol::nullopt;
    }
    sol::state_view lua(s);
    sol::table outTable;
    if (!ReadLuaTableFromText(lua, text, "@" + relativePath, outTable, code, errMsg)) {
      Logger::Error("storage.read_table: " + relativePath + ": " + errMsg);
      return sol::nullopt;
    }
    return outTable;
  } catch (const std::exception& e) {
    Logger::Error("storage.read_table: " + relativePath + ": " + e.what());
    return sol::nullopt;
  } catch (...) {
    Logger::Error("storage.read_table: " + relativePath + ": unknown exception");
    return sol::nullopt;
  }
}

sol::table List(LuaBindingContext& ctx, const std::string& relativePath, sol::this_state s) {
  sol::state_view lua(s);
  sol::table names = lua.create_table();
  const std::string fullPath = ResolveStoragePath(ctx, relativePath, "list");
  if (fullPath.empty()) return names;

  std::error_code ec;
  std::vector<std::string> entries;
  for (const auto& entry : std::filesystem::directory_iterator(fullPath, ec)) {
    entries.push_back(entry.path().filename().string());
  }
  std::sort(entries.begin(), entries.end());
  for (size_t i = 0; i < entries.size(); ++i) {
    names[i + 1] = entries[i];
  }
  return names;
}

std::string MakeRelativeToRoot(const std::string& root, const std::string& fullPath) {
  const auto rel = std::filesystem::path(fullPath).lexically_relative(std::filesystem::path(root).lexically_normal());
  if (!rel.empty() && *rel.begin() != "..") {
    return rel.generic_string();
  }
  return std::filesystem::path(fullPath).filename().string();
}

sol::table MakeErrorTable(sol::state_view& lua, const std::string& code, const std::string& msg,
                          const std::string& relPath) {
  sol::table err = lua.create_table();
  err["ok"] = false;
  err["code"] = code;
  err["message"] = msg;
  err["path"] = relPath;
  return err;
}

bool SerializeWithReturnPrefix(const sol::table& tbl, std::string& out, std::string& outError) {
  out = "return ";
  if (!lua_table_serializer::Serialize(tbl, out, &outError)) {
    return false;
  }
  out += '\n';
  return true;
}

void ApplyWriteSaveOptions(const sol::optional<sol::table>& opts, octarine::SaveEnvelopePackOptions& packOpts,
                           int& maxBackups) {
  packOpts.compress = GetBoolOpt(opts, "compress", true);
  packOpts.sign = GetBoolOpt(opts, "sign", true);
  const bool allowBackup = GetBoolOpt(opts, "backup", true);
  maxBackups = allowBackup ? static_cast<int>(std::clamp<std::int64_t>(GetIntOpt(opts, "max_backups", 1), 0, 64)) : 0;
  packOpts.schemaVersion = static_cast<std::uint32_t>(std::max<std::int64_t>(0, GetIntOpt(opts, "schema_version", 0)));
  packOpts.key = GetKeyOpt(opts);
  if (!opts.has_value()) return;
  std::int64_t ts = 0;
  if (TryLuaNumberToInt64((*opts)["timestamp_utc"], ts) && ts >= 0) {
    packOpts.timestampUtc = static_cast<std::uint64_t>(ts);
  }
}

bool SerializeOptionalMetaOpt(const sol::optional<sol::table>& opts, std::string& outMetaText, std::string& outError) {
  if (!opts.has_value()) return true;
  const sol::object metaObj = (*opts)["meta"];
  if (!metaObj.valid() || metaObj == sol::lua_nil) return true;
  if (metaObj.get_type() != sol::type::table) {
    outError = "meta option must be a table";
    return false;
  }
  return SerializeWithReturnPrefix(metaObj.as<sol::table>(), outMetaText, outError);
}

std::tuple<bool, sol::optional<std::string>> WriteSave(LuaBindingContext& ctx, const std::string& relativePath,
                                                       const sol::table& data, const sol::optional<sol::table>& opts) {
  try {
    const std::string fullPath = ResolveStoragePath(ctx, relativePath, "write_save");
    if (fullPath.empty()) {
      return {false, std::string("invalid or unsafe save path")};
    }

    octarine::SaveEnvelopePackOptions packOpts;
    int maxBackups = 1;
    ApplyWriteSaveOptions(opts, packOpts, maxBackups);

    std::string payloadText;
    std::string serErr;
    if (!SerializeWithReturnPrefix(data, payloadText, serErr)) {
      Logger::Error("storage.write_save: " + relativePath + ": " + serErr);
      return {false, serErr};
    }

    std::string metaText;
    if (!SerializeOptionalMetaOpt(opts, metaText, serErr)) {
      Logger::Error("storage.write_save: meta serialization failed for " + relativePath + ": " + serErr);
      return {false, serErr};
    }

    std::string packed;
    std::string packErr;
    if (octarine::SaveEnvelope::Pack(payloadText, metaText, packOpts, packed, &packErr) !=
        octarine::SaveEnvelopeError::Ok) {
      Logger::Error("storage.write_save: " + relativePath + ": " + packErr);
      return {false, packErr};
    }

    if (!file_sandbox::WriteFileAtomicWithBackup(fullPath, packed, maxBackups)) {
      return {false, std::string("failed to write save file atomically")};
    }
    return {true, sol::nullopt};
  } catch (const std::exception& e) {
    Logger::Error("storage.write_save: " + relativePath + ": " + e.what());
    return {false, std::string(e.what())};
  } catch (...) {
    Logger::Error("storage.write_save: " + relativePath + ": unknown exception");
    return {false, std::string("unknown exception during write_save")};
  }
}

bool HasOcsvMagic(std::string_view bytes) noexcept {
  return bytes.size() >= octarine::kSaveEnvelopeMagic.size() &&
         std::memcmp(bytes.data(), octarine::kSaveEnvelopeMagic.data(), octarine::kSaveEnvelopeMagic.size()) == 0;
}

bool LoadOcsvCandidate(sol::state_view& lua, std::string_view fileBytes, const std::string& relPath,
                       const octarine::SaveEnvelopeUnpackOptions& unpackOpts, sol::table& outData, sol::table& outInfo,
                       std::string& outCode, std::string& outMsg) {
  octarine::SaveEnvelopeResult res;
  const auto envErr = octarine::SaveEnvelope::Unpack(fileBytes, unpackOpts, res, &outMsg);
  if (envErr != octarine::SaveEnvelopeError::Ok) {
    outCode = octarine::SaveEnvelopeErrorToString(envErr);
    return false;
  }
  lua_table_serializer::DeserializeLimits payloadLimits;
  payloadLimits.maxBytes = unpackOpts.maxUncompressedBytes;
  if (!lua_table_serializer::Deserialize(lua, res.payload, outData, &outMsg, payloadLimits)) {
    outCode = "corrupt";
    return false;
  }
  outInfo = lua.create_table();
  outInfo["ok"] = true;
  outInfo["loaded_path"] = relPath;
  outInfo["schema_version"] = static_cast<lua_Integer>(res.header.schemaVersion);
  outInfo["envelope_version"] = static_cast<lua_Integer>(res.header.envelopeVersion);
  outInfo["timestamp_utc"] = static_cast<lua_Integer>(res.header.timestampUtc);
  outInfo["compressed"] = (res.header.flags & octarine::kSaveFlagCompressed) != 0;
  outInfo["signed"] = (res.header.flags & octarine::kSaveFlagKeyedMac) != 0;
  if (!res.meta.empty()) {
    sol::table metaTable;
    std::string metaErr;
    lua_table_serializer::DeserializeLimits metaLimits;
    metaLimits.maxBytes = unpackOpts.maxMetaBytes;
    if (lua_table_serializer::Deserialize(lua, res.meta, metaTable, &metaErr, metaLimits)) {
      outInfo["meta"] = metaTable;
    }
  }
  return true;
}

bool TryLoadCandidate(sol::state_view& lua, const std::filesystem::path& fullPath, const std::string& relPath,
                      const octarine::SaveEnvelopeUnpackOptions& unpackOpts, sol::table& outData, sol::table& outInfo,
                      std::string& outCode, std::string& outMsg, bool& outExisted) {
  std::string fileBytes;
  const std::size_t maxFileRead = unpackOpts.maxUncompressedBytes + unpackOpts.maxMetaBytes + 1024ULL * 1024ULL;
  if (!ReadFileCapped(fullPath, maxFileRead, fileBytes, outCode, outMsg)) {
    outExisted = (outCode != "not_found");
    return false;
  }
  outExisted = true;
  return LoadOcsvCandidate(lua, fileBytes, relPath, unpackOpts, outData, outInfo, outCode, outMsg);
}

std::vector<std::string> CollectSaveCandidates(const std::string& fullPath, bool useBackup) {
  std::vector<std::string> candidates = {fullPath};
  if (useBackup) {
    for (auto& bak : file_sandbox::GetBackupPaths(fullPath)) {
      candidates.push_back(std::move(bak));
    }
  }
  return candidates;
}

sol::table QuarantineFailedCandidates(sol::state_view& lua, const std::string& root,
                                      const std::vector<std::string>& candidateFullPaths) {
  sol::table quarantined = lua.create_table();
  std::size_t qIdx = 0;
  for (const auto& candFull : candidateFullPaths) {
    const std::string qPath = file_sandbox::QuarantineCorruptFile(candFull);
    if (!qPath.empty()) {
      quarantined[++qIdx] = MakeRelativeToRoot(root, qPath);
    }
  }
  return quarantined;
}

bool IsQuarantinableSaveError(const std::string& code, bool hasExplicitKey) noexcept {
  if (code == "corrupt" || code == "invalid_format" || code == "decompression_failed") {
    return true;
  }
  // When using the game's built-in key, also quarantine unrecoverable bit-flips/tampered files
  // so subsequent auto-saves never overwrite evidence; spare explicit key-override probes.
  return !hasExplicitKey && code == "tampered";
}

struct CandidateLoopResult {
  bool loaded{false};
  bool anyExisted{false};
  sol::table data;
  sol::table info;
  sol::table attempted;
  std::vector<std::string> corruptCandidatePaths;
  std::string primaryCode;
  std::string primaryMsg;
  std::string firstExistedCode;
  std::string firstExistedMsg;
};

void RecordAttemptEntry(sol::state_view& lua, sol::table& attempted, std::size_t idx, const std::string& rel,
                        const std::string& code, const std::string& msg) {
  sol::table entry = lua.create_table();
  entry["path"] = rel;
  entry["code"] = code;
  entry["message"] = msg;
  attempted[idx] = entry;
}

void RecordFailedCandidate(sol::state_view& lua, CandidateLoopResult& acc, std::size_t idx, std::size_t& attemptIdx,
                           const std::string& candFull, const std::string& candRel, const std::string& errCode,
                           const std::string& errMsg, bool existed, bool hasExplicitKey) {
  if (idx == 0) {
    acc.primaryCode = errCode;
    acc.primaryMsg = errMsg;
  }
  if (!existed) return;
  acc.anyExisted = true;
  if (acc.firstExistedCode.empty()) {
    acc.firstExistedCode = errCode;
    acc.firstExistedMsg = errMsg;
  }
  if (IsQuarantinableSaveError(errCode, hasExplicitKey)) {
    acc.corruptCandidatePaths.push_back(candFull);
  }
  RecordAttemptEntry(lua, acc.attempted, ++attemptIdx, candRel, errCode, errMsg);
}

CandidateLoopResult AttemptSaveCandidates(sol::state_view& lua, const std::string& root,
                                          const std::string& relativePath,
                                          const std::vector<std::string>& candidateFullPaths,
                                          const octarine::SaveEnvelopeUnpackOptions& unpackOpts) {
  CandidateLoopResult acc;
  acc.attempted = lua.create_table();
  std::size_t attemptIdx = 0;

  for (std::size_t i = 0; i < candidateFullPaths.size(); ++i) {
    const std::string candRel = MakeRelativeToRoot(root, candidateFullPaths[i]);
    std::string errCode;
    std::string errMsg;
    bool existed = false;
    if (TryLoadCandidate(lua, candidateFullPaths[i], candRel, unpackOpts, acc.data, acc.info, errCode, errMsg,
                         existed)) {
      acc.loaded = true;
      acc.info["path"] = relativePath;
      acc.info["recovered_from_backup"] = (i > 0);
      if (i > 0 && !acc.primaryCode.empty()) {
        acc.info["primary_error"] = acc.primaryCode;
        acc.info["primary_error_message"] = acc.primaryMsg;
      }
      return acc;
    }
    RecordFailedCandidate(lua, acc, i, attemptIdx, candidateFullPaths[i], candRel, errCode, errMsg, existed,
                          unpackOpts.key.has_value());
  }
  return acc;
}

sol::table BuildReadSaveFailureTable(sol::state_view& lua, const std::string& root, const std::string& relativePath,
                                     const CandidateLoopResult& res, bool quarantineOnCorrupt, bool quiet) {
  const bool missingPrimary = (res.primaryCode.empty() || res.primaryCode == "not_found");
  const std::string& rawCode = missingPrimary ? res.firstExistedCode : res.primaryCode;
  const std::string& rawMsg = missingPrimary ? res.firstExistedMsg : res.primaryMsg;
  const std::string finalCode = rawCode.empty() ? std::string("corrupt") : rawCode;
  const std::string finalMsg = rawMsg.empty() ? std::string("save files unreadable") : rawMsg;

  sol::table errTable = MakeErrorTable(lua, finalCode, finalMsg, relativePath);
  errTable["attempted"] = res.attempted;
  if (quarantineOnCorrupt && !res.corruptCandidatePaths.empty()) {
    errTable["quarantined"] = QuarantineFailedCandidates(lua, root, res.corruptCandidatePaths);
  }
  const std::string logLine = "storage.read_save: " + relativePath + " failed (" + finalCode + "): " + finalMsg;
  if (quiet) {
    Logger::Warn(logLine);
  } else {
    Logger::Error(logLine);
  }
  return errTable;
}

std::tuple<sol::optional<sol::table>, sol::table> ReadSave(LuaBindingContext& ctx, const std::string& relativePath,
                                                           const sol::optional<sol::table>& opts, sol::this_state s) {
  sol::state_view lua(s);
  try {
    const std::string root = ctx.GetSaveDataPath();
    const std::string fullPath = ResolveStoragePath(ctx, relativePath, "read_save");
    if (fullPath.empty()) {
      return {sol::nullopt, MakeErrorTable(lua, "invalid_path", "invalid or unsafe save path", relativePath)};
    }

    octarine::SaveEnvelopeUnpackOptions unpackOpts;
    unpackOpts.requireSignature = GetBoolOpt(opts, "require_signature", false);
    unpackOpts.key = GetKeyOpt(opts);
    unpackOpts.maxUncompressedBytes = static_cast<std::size_t>(std::clamp<std::int64_t>(
        GetIntOpt(opts, "max_bytes", static_cast<std::int64_t>(octarine::kSaveEnvelopeDefaultMaxPayloadBytes)), 1,
        kMaxConfigurableSaveBytes));
    const bool quarantineOnCorrupt = GetBoolOpt(opts, "quarantine_on_corrupt", false);
    const bool quiet = GetBoolOpt(opts, "quiet", false);

    const auto candidateFullPaths = CollectSaveCandidates(fullPath, GetBoolOpt(opts, "use_backup", true));
    const CandidateLoopResult res = AttemptSaveCandidates(lua, root, relativePath, candidateFullPaths, unpackOpts);
    if (res.loaded) {
      return {res.data, res.info};
    }
    if (!res.anyExisted) {
      return {sol::nullopt, MakeErrorTable(lua, "not_found", "save file not found", relativePath)};
    }
    return {sol::nullopt, BuildReadSaveFailureTable(lua, root, relativePath, res, quarantineOnCorrupt, quiet)};
  } catch (const std::exception& e) {
    Logger::Error("storage.read_save: " + relativePath + ": " + e.what());
    return {sol::nullopt, MakeErrorTable(lua, "io_error", e.what(), relativePath)};
  } catch (...) {
    Logger::Error("storage.read_save: " + relativePath + ": unknown exception");
    return {sol::nullopt, MakeErrorTable(lua, "io_error", "unknown exception during read_save", relativePath)};
  }
}

octarine::SaveEnvelopeError ValidatePrefixHeaderForPeek(std::string_view prefix, std::size_t maxMetaBytes,
                                                        std::uint32_t& outMetaSize, std::string& outErrCode,
                                                        std::string& outErrMsg) {
  if (!HasOcsvMagic(prefix)) {
    outErrCode = "invalid_format";
    outErrMsg = "invalid OCSV magic";
    return octarine::SaveEnvelopeError::InvalidFormat;
  }
  const auto* hdrBytes = reinterpret_cast<const std::uint8_t*>(prefix.data());
  const auto envVer = static_cast<std::uint16_t>(static_cast<std::uint16_t>(hdrBytes[4]) |
                                                 (static_cast<std::uint16_t>(hdrBytes[5]) << 8U));
  if (envVer != octarine::kSaveEnvelopeVersion) {
    outErrCode = "unsupported_version";
    outErrMsg = "unsupported OCSV envelope version " + std::to_string(envVer);
    return octarine::SaveEnvelopeError::UnsupportedVersion;
  }
  const auto* p = hdrBytes + 28;
  outMetaSize = static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8U) |
                (static_cast<std::uint32_t>(p[2]) << 16U) | (static_cast<std::uint32_t>(p[3]) << 24U);
  if (outMetaSize > maxMetaBytes) {
    outErrCode = "too_large";
    outErrMsg = "metadata size exceeds limit";
    return octarine::SaveEnvelopeError::TooLarge;
  }
  return octarine::SaveEnvelopeError::Ok;
}

octarine::SaveEnvelopeError ReadPrefixAndPeekMeta(const std::filesystem::path& path, std::size_t maxMetaBytes,
                                                  octarine::SaveEnvelopeHeader& outHdr, std::string& outMetaBytes,
                                                  std::string& outErrCode, std::string& outErrMsg) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    outErrCode = "not_found";
    outErrMsg = "save file not found";
    return octarine::SaveEnvelopeError::InvalidFormat;
  }
  if (std::filesystem::is_directory(path, ec)) {
    outErrCode = "io_error";
    outErrMsg = "path is a directory";
    return octarine::SaveEnvelopeError::InvalidFormat;
  }
  const auto fileSize = std::filesystem::file_size(path, ec);
  if (ec) {
    outErrCode = "io_error";
    outErrMsg = "cannot stat save file: " + ec.message();
    return octarine::SaveEnvelopeError::InvalidFormat;
  }
  std::ifstream file(path, std::ios::binary);
  if (!file.is_open()) {
    outErrCode = "io_error";
    outErrMsg = "failed to open save file";
    return octarine::SaveEnvelopeError::InvalidFormat;
  }
  std::string prefix(octarine::kSaveEnvelopeHeaderSize, '\0');
  file.read(prefix.data(), static_cast<std::streamsize>(prefix.size()));
  if (file.gcount() != static_cast<std::streamsize>(octarine::kSaveEnvelopeHeaderSize)) {
    outErrCode = "invalid_format";
    outErrMsg = "save file shorter than OCSV header";
    return octarine::SaveEnvelopeError::InvalidFormat;
  }
  std::uint32_t metaSize = 0;
  const auto prefixErr = ValidatePrefixHeaderForPeek(prefix, maxMetaBytes, metaSize, outErrCode, outErrMsg);
  if (prefixErr != octarine::SaveEnvelopeError::Ok) {
    return prefixErr;
  }
  if (metaSize > 0) {
    prefix.resize(octarine::kSaveEnvelopeHeaderSize + metaSize);
    file.read(prefix.data() + octarine::kSaveEnvelopeHeaderSize, static_cast<std::streamsize>(metaSize));
    if (file.gcount() != static_cast<std::streamsize>(metaSize)) {
      outErrCode = "corrupt";
      outErrMsg = "truncated metadata block";
      return octarine::SaveEnvelopeError::Corrupt;
    }
  }
  const auto err = octarine::SaveEnvelope::PeekMeta(prefix, outHdr, outMetaBytes, maxMetaBytes, &outErrMsg);
  if (err != octarine::SaveEnvelopeError::Ok) {
    outErrCode = octarine::SaveEnvelopeErrorToString(err);
    return err;
  }
  const std::uint64_t expectedTotal =
      static_cast<std::uint64_t>(octarine::kSaveEnvelopeMinSize) + outHdr.metaSize + outHdr.compressedSize;
  if (static_cast<std::uint64_t>(fileSize) != expectedTotal) {
    outErrCode = "corrupt";
    outErrMsg = "OCSV file size mismatch";
    return octarine::SaveEnvelopeError::Corrupt;
  }
  return octarine::SaveEnvelopeError::Ok;
}

std::tuple<sol::optional<sol::table>, sol::table> PeekSaveMeta(LuaBindingContext& ctx, const std::string& relativePath,
                                                               const sol::optional<sol::table>& opts,
                                                               sol::this_state s) {
  sol::state_view lua(s);
  try {
    const std::string fullPath = ResolveStoragePath(ctx, relativePath, "peek_save_meta");
    if (fullPath.empty()) {
      return {sol::nullopt, MakeErrorTable(lua, "invalid_path", "invalid or unsafe save path", relativePath)};
    }
    const auto maxMetaBytes = static_cast<std::size_t>(std::max<std::int64_t>(
        64, GetIntOpt(opts, "max_meta_bytes", static_cast<std::int64_t>(octarine::kSaveEnvelopeDefaultMaxMetaBytes))));

    octarine::SaveEnvelopeHeader hdr{};
    std::string metaBytes;
    std::string errCode;
    std::string errMsg;
    if (ReadPrefixAndPeekMeta(fullPath, maxMetaBytes, hdr, metaBytes, errCode, errMsg) !=
        octarine::SaveEnvelopeError::Ok) {
      return {sol::nullopt, MakeErrorTable(lua, errCode, errMsg, relativePath)};
    }

    sol::table metaTable = lua.create_table();
    if (!metaBytes.empty()) {
      std::string parseErr;
      if (!lua_table_serializer::Deserialize(lua, metaBytes, metaTable, &parseErr)) {
        return {sol::nullopt, MakeErrorTable(lua, "corrupt", parseErr, relativePath)};
      }
    }

    sol::table info = lua.create_table();
    info["ok"] = true;
    info["path"] = relativePath;
    info["has_meta"] = !metaBytes.empty();
    info["schema_version"] = static_cast<lua_Integer>(hdr.schemaVersion);
    info["envelope_version"] = static_cast<lua_Integer>(hdr.envelopeVersion);
    info["timestamp_utc"] = static_cast<lua_Integer>(hdr.timestampUtc);
    info["compressed"] = (hdr.flags & octarine::kSaveFlagCompressed) != 0;
    info["signed"] = (hdr.flags & octarine::kSaveFlagKeyedMac) != 0;
    info["uncompressed_size"] = static_cast<lua_Integer>(hdr.uncompressedSize);
    info["compressed_size"] = static_cast<lua_Integer>(hdr.compressedSize);
    return {metaTable, info};
  } catch (const std::exception& e) {
    return {sol::nullopt, MakeErrorTable(lua, "io_error", e.what(), relativePath)};
  } catch (...) {
    return {sol::nullopt, MakeErrorTable(lua, "io_error", "unknown exception during peek_save_meta", relativePath)};
  }
}

std::uint64_t FileTimeToUnixSeconds(const std::filesystem::path& path) {
  std::error_code ec;
  const auto ftime = std::filesystem::last_write_time(path, ec);
  if (ec) return 0;
  const auto sysNow = std::chrono::system_clock::now();
  const auto fileNow = std::filesystem::file_time_type::clock::now();
  const auto sysTime = std::chrono::time_point_cast<std::chrono::system_clock::duration>(ftime - fileNow + sysNow);
  const auto secs = std::chrono::duration_cast<std::chrono::seconds>(sysTime.time_since_epoch()).count();
  return secs > 0 ? static_cast<std::uint64_t>(secs) : 0ULL;
}

bool ShouldIncludeSaveEntry(const std::string& filename) {
  if (filename.find(".corrupt.") != std::string::npos) return false;
  return filename.size() >= 4 && filename.compare(filename.size() - 4, 4, ".sav") == 0;
}

struct ListedSaveItem {
  std::string name;
  std::string relPath;
  bool valid{false};
  std::uint64_t sizeBytes{0};
  std::uint64_t timestampUtc{0};
  std::uint32_t schemaVersion{0};
  std::string errorCode;
  sol::optional<sol::table> meta;
};

void PopulateOcsvSaveItem(sol::state_view& lua, const std::filesystem::path& path, bool peekMeta,
                          ListedSaveItem& item) {
  octarine::SaveEnvelopeHeader hdr{};
  std::string metaBytes;
  std::string errCode;
  std::string errMsg;
  if (ReadPrefixAndPeekMeta(path, octarine::kSaveEnvelopeDefaultMaxMetaBytes, hdr, metaBytes, errCode, errMsg) !=
      octarine::SaveEnvelopeError::Ok) {
    item.valid = false;
    item.errorCode = errCode;
    return;
  }
  item.valid = true;
  item.timestampUtc = hdr.timestampUtc;
  item.schemaVersion = hdr.schemaVersion;
  if (!peekMeta) return;

  sol::table metaTbl = lua.create_table();
  std::string parseErr;
  if (metaBytes.empty() || lua_table_serializer::Deserialize(lua, metaBytes, metaTbl, &parseErr)) {
    item.meta = metaTbl;
  } else {
    item.valid = false;
    item.errorCode = "corrupt";
  }
}

sol::table BuildSaveItemRow(sol::state_view& lua, const ListedSaveItem& it) {
  sol::table row = lua.create_table();
  row["name"] = it.name;
  row["path"] = it.relPath;
  row["valid"] = it.valid;
  row["size_bytes"] = static_cast<lua_Integer>(it.sizeBytes);
  row["timestamp_utc"] = static_cast<lua_Integer>(it.timestampUtc);
  row["schema_version"] = static_cast<lua_Integer>(it.schemaVersion);
  if (!it.errorCode.empty()) row["error"] = it.errorCode;
  if (it.meta.has_value()) row["meta"] = *it.meta;
  return row;
}

std::string JoinRelPath(const std::string& cleanDir, const std::string& fname) {
  if (cleanDir.empty()) return fname;
  std::string joined = cleanDir;
  joined += '/';
  joined += fname;
  return joined;
}

std::vector<ListedSaveItem> CollectListedSaveItems(sol::state_view& lua, const std::string& fullDir,
                                                   const std::string& cleanDir, bool peekMeta) {
  std::vector<ListedSaveItem> items;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(fullDir, ec)) {
    if (!entry.is_regular_file(ec)) continue;
    const std::string fname = entry.path().filename().string();
    if (!ShouldIncludeSaveEntry(fname)) continue;

    ListedSaveItem item;
    item.name = fname;
    item.relPath = JoinRelPath(cleanDir, fname);
    item.sizeBytes = static_cast<std::uint64_t>(entry.file_size(ec));
    item.timestampUtc = FileTimeToUnixSeconds(entry.path());
    PopulateOcsvSaveItem(lua, entry.path(), peekMeta, item);
    items.push_back(std::move(item));
  }
  return items;
}

void SortListedSaveItems(std::vector<ListedSaveItem>& items, const std::string& sortBy) {
  if (sortBy == "timestamp_desc") {
    std::sort(items.begin(), items.end(), [](const ListedSaveItem& a, const ListedSaveItem& b) {
      if (a.timestampUtc != b.timestampUtc) return a.timestampUtc > b.timestampUtc;
      return a.name < b.name;
    });
  } else {
    std::sort(items.begin(), items.end(),
              [](const ListedSaveItem& a, const ListedSaveItem& b) { return a.name < b.name; });
  }
}

sol::table ListSaves(LuaBindingContext& ctx, const std::string& dirRel, const sol::optional<sol::table>& opts,
                     sol::this_state s) {
  sol::state_view lua(s);
  sol::table out = lua.create_table();
  try {
    const std::string fullDir = ResolveStoragePath(ctx, dirRel, "list_saves");
    if (fullDir.empty()) return out;
    std::error_code ec;
    if (!std::filesystem::exists(fullDir, ec) || !std::filesystem::is_directory(fullDir, ec)) {
      return out;
    }

    const bool peekMeta = GetBoolOpt(opts, "peek_meta", false);
    const std::string sortBy = GetStringOpt(opts, "sort_by", "name_asc");
    const std::string cleanDir =
        (!dirRel.empty() && dirRel.back() == '/') ? dirRel.substr(0, dirRel.size() - 1) : dirRel;

    auto items = CollectListedSaveItems(lua, fullDir, cleanDir, peekMeta);
    SortListedSaveItems(items, sortBy);
    for (std::size_t i = 0; i < items.size(); ++i) {
      out[i + 1] = BuildSaveItemRow(lua, items[i]);
    }
    return out;
  } catch (const std::exception& e) {
    Logger::Error("storage.list_saves: " + std::string(e.what()));
    return out;
  } catch (...) {
    Logger::Error("storage.list_saves: unknown exception");
    return out;
  }
}

bool RemoveSave(LuaBindingContext& ctx, const std::string& relativePath) {
  try {
    const std::string fullPath = ResolveStoragePath(ctx, relativePath, "remove_save");
    if (fullPath.empty()) return false;
    return file_sandbox::RemoveWithSidecars(fullPath);
  } catch (const std::exception& e) {
    Logger::Error("storage.remove_save: " + relativePath + ": " + e.what());
    return false;
  } catch (...) {
    return false;
  }
}

std::tuple<bool, sol::optional<std::string>> CopySave(LuaBindingContext& ctx, const std::string& srcPath,
                                                      const std::string& dstPath) {
  try {
    const std::string srcFull = ResolveStoragePath(ctx, srcPath, "copy_save");
    const std::string dstFull = ResolveStoragePath(ctx, dstPath, "copy_save");
    if (srcFull.empty() || dstFull.empty()) {
      return {false, std::string("invalid or unsafe save path")};
    }
    std::string bytes;
    std::string errCode;
    std::string errMsg;
    if (!ReadFileCapped(srcFull, kMaxCopySaveBytes, bytes, errCode, errMsg)) {
      return {false, errMsg};
    }
    if (srcFull == dstFull) {
      return {true, sol::nullopt};
    }
    if (!file_sandbox::WriteFileAtomicWithBackup(dstFull, bytes, 1)) {
      return {false, std::string("failed to write destination save file")};
    }
    return {true, sol::nullopt};
  } catch (const std::exception& e) {
    Logger::Error("storage.copy_save: " + std::string(e.what()));
    return {false, std::string(e.what())};
  } catch (...) {
    return {false, std::string("unknown exception during copy_save")};
  }
}

}  // namespace

void LuaModuleBinding<StorageModule>::install(sol::state& lua, LuaBindingContext& ctx) {
  using octarine::lua_schema::LuaSchemaRegistry;
  sol::table storage = lua.create_table();
  LuaSchemaRegistry::SetFunction(
      storage, "storage", "write",
      [&ctx](const std::string& path, const std::string& contents) -> bool { return Write(ctx, path, contents); });
  LuaSchemaRegistry::SetFunction(
      storage, "storage", "read",
      [&ctx](const std::string& path) -> sol::optional<std::string> { return Read(ctx, path); });
  LuaSchemaRegistry::SetFunction(
      storage, "storage", "write_table",
      [&ctx](const std::string& path, const sol::table& value) -> bool { return WriteTable(ctx, path, value); });
  LuaSchemaRegistry::SetFunction(storage, "storage", "read_table",
                                 [&ctx](const std::string& path, sol::this_state s) -> sol::optional<sol::table> {
                                   return ReadTable(ctx, path, s);
                                 });
  LuaSchemaRegistry::SetFunction(storage, "storage", "exists",
                                 [&ctx](const std::string& path) -> bool { return Exists(ctx, path); });
  LuaSchemaRegistry::SetFunction(storage, "storage", "remove",
                                 [&ctx](const std::string& path) -> bool { return Remove(ctx, path); });
  // Path optional: storage.list() lists the save-data root itself.
  LuaSchemaRegistry::SetFunction(storage, "storage", "list",
                                 [&ctx](const sol::optional<std::string>& path, sol::this_state s) -> sol::table {
                                   return List(ctx, path.value_or(""), s);
                                 });
  LuaSchemaRegistry::SetFunction(
      storage, "storage", "write_save",
      [&ctx](const std::string& path, const sol::table& data, const sol::optional<sol::table>& opts)
          -> std::tuple<bool, sol::optional<std::string>> { return WriteSave(ctx, path, data, opts); });
  LuaSchemaRegistry::SetFunction(storage, "storage", "read_save",
                                 [&ctx](const std::string& path, const sol::optional<sol::table>& opts,
                                        sol::this_state s) -> std::tuple<sol::optional<sol::table>, sol::table> {
                                   return ReadSave(ctx, path, opts, s);
                                 });
  LuaSchemaRegistry::SetFunction(storage, "storage", "peek_save_meta",
                                 [&ctx](const std::string& path, const sol::optional<sol::table>& opts,
                                        sol::this_state s) -> std::tuple<sol::optional<sol::table>, sol::table> {
                                   return PeekSaveMeta(ctx, path, opts, s);
                                 });
  LuaSchemaRegistry::SetFunction(
      storage, "storage", "list_saves",
      [&ctx](const sol::optional<std::string>& dir, const sol::optional<sol::table>& opts,
             sol::this_state s) -> sol::table { return ListSaves(ctx, dir.value_or(""), opts, s); });
  LuaSchemaRegistry::SetFunction(storage, "storage", "remove_save",
                                 [&ctx](const std::string& path) -> bool { return RemoveSave(ctx, path); });
  LuaSchemaRegistry::SetFunction(
      storage, "storage", "copy_save",
      [&ctx](const std::string& srcPath, const std::string& dstPath) -> std::tuple<bool, sol::optional<std::string>> {
        return CopySave(ctx, srcPath, dstPath);
      });
  lua["storage"] = storage;
}
