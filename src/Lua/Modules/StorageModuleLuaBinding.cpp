#include "Lua/Modules/StorageModuleLuaBinding.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "Crypto/KeyDerivation.h"
#include "ECS/Registry.h"
#include "General/Logger.h"
#include "General/SaveEnvelope.h"
#include "General/SaveStore.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/LuaSchemaRegistry.h"
#include "Lua/LuaTableSaveCodec.h"

namespace {

constexpr std::size_t kMaxPlainTableBytes = 32ULL * 1024ULL * 1024ULL;

bool SameRootPath(std::string_view a, std::string_view b) {
  auto trimTrailingSep = [](std::string_view s) {
    while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) {
      s.remove_suffix(1);
    }
    return s;
  };
  return std::filesystem::path(trimTrailingSep(a)).lexically_normal() ==
         std::filesystem::path(trimTrailingSep(b)).lexically_normal();
}

const octarine::SaveStore* ResolveSaveStore(LuaBindingContext& ctx, std::optional<octarine::SaveStore>& scratchStore) {
  const std::string root = ctx.GetSaveDataPath();
  if (Registry* reg = ctx.GetRegistry(); reg != nullptr) {
    if (const auto* store = reg->TryGet<octarine::SaveStore>();
        store != nullptr && SameRootPath(store->GetRootPath(), root)) {
      return store;
    }
  }
  scratchStore.emplace(root);
  return &(*scratchStore);
}

bool GetBoolOpt(const sol::optional<sol::table>& opts, const char* key, bool defaultVal) {
  if (!opts.has_value()) return defaultVal;
  const sol::object obj = opts->get<sol::object>(key);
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

std::string GetStringOpt(const sol::optional<sol::table>& opts, const char* key, std::string defaultVal) {
  if (!opts.has_value()) return defaultVal;
  const sol::object obj = opts->get<sol::object>(key);
  return obj.get_type() == sol::type::string ? obj.as<std::string>() : defaultVal;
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

sol::table BuildStringArrayTable(sol::state_view& lua, const std::vector<std::string>& items) {
  sol::table tbl = lua.create_table();
  for (std::size_t i = 0; i < items.size(); ++i) {
    tbl[i + 1] = items[i];
  }
  return tbl;
}

sol::table BuildAttemptedTable(sol::state_view& lua, const std::vector<octarine::SaveAttemptRecord>& attempted) {
  sol::table tbl = lua.create_table();
  for (std::size_t i = 0; i < attempted.size(); ++i) {
    sol::table entry = lua.create_table();
    entry["path"] = attempted[i].path;
    entry["code"] = octarine::SaveErrorCodeToString(attempted[i].code);
    entry["message"] = attempted[i].message;
    tbl[i + 1] = entry;
  }
  return tbl;
}

bool Write(LuaBindingContext& ctx, const std::string& relativePath, const std::string& contents) {
  std::optional<octarine::SaveStore> scratch;
  return ResolveSaveStore(ctx, scratch)->WriteRaw(relativePath, contents);
}

sol::optional<std::string> Read(LuaBindingContext& ctx, const std::string& relativePath) {
  std::optional<octarine::SaveStore> scratch;
  std::string contents;
  if (!ResolveSaveStore(ctx, scratch)->ReadRaw(relativePath, contents)) {
    return sol::nullopt;
  }
  return contents;
}

bool Exists(LuaBindingContext& ctx, const std::string& relativePath) {
  std::optional<octarine::SaveStore> scratch;
  return ResolveSaveStore(ctx, scratch)->Exists(relativePath);
}

bool Remove(LuaBindingContext& ctx, const std::string& relativePath) {
  std::optional<octarine::SaveStore> scratch;
  return ResolveSaveStore(ctx, scratch)->RemoveRaw(relativePath);
}

bool WriteTable(LuaBindingContext& ctx, const std::string& relativePath, const sol::table& value, sol::this_state s) {
  std::optional<octarine::SaveStore> scratch;
  const octarine::SaveStore* store = ResolveSaveStore(ctx, scratch);
  octarine::LuaTableSaveCodec codec(sol::state_view{s});
  std::string text;
  std::string error;
  if (!codec.Encode(value, text, &error)) {
    Logger::Error("storage.write_table: " + relativePath + ": " + error);
    return false;
  }
  return store->WriteRaw(relativePath, text);
}

sol::optional<sol::table> ReadTable(LuaBindingContext& ctx, const std::string& relativePath, sol::this_state s) {
  try {
    std::optional<octarine::SaveStore> scratch;
    const octarine::SaveStore* store = ResolveSaveStore(ctx, scratch);
    std::string text;
    octarine::SaveErrorCode code = octarine::SaveErrorCode::Ok;
    std::string errMsg;
    if (!store->ReadRaw(relativePath, text, kMaxPlainTableBytes, &code, &errMsg)) {
      if (code != octarine::SaveErrorCode::NotFound) {
        Logger::Error("storage.read_table: " + relativePath + ": " + errMsg);
      }
      return sol::nullopt;
    }

    octarine::LuaTableSaveCodecOptions codecOpts;
    codecOpts.allowSandboxFallback = true;
    codecOpts.chunkName = "@" + relativePath;
    codecOpts.limits.maxBytes = kMaxPlainTableBytes;
    octarine::LuaTableSaveCodec codec(sol::state_view{s}, std::move(codecOpts));

    sol::table outTable;
    if (!codec.DecodeWithCode(text, outTable, code, errMsg)) {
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
  std::optional<octarine::SaveStore> scratch;
  return BuildStringArrayTable(lua, ResolveSaveStore(ctx, scratch)->ListEntries(relativePath));
}

octarine::SaveWriteOptions ParseWriteSaveOptions(const sol::optional<sol::table>& opts) {
  octarine::SaveWriteOptions writeOpts;
  if (!opts.has_value()) return writeOpts;

  if (const sol::object obj = opts->get<sol::object>("compress"); obj.get_type() == sol::type::boolean) {
    writeOpts.compress = obj.as<bool>();
  }
  if (const sol::object obj = opts->get<sol::object>("sign"); obj.get_type() == sol::type::boolean) {
    writeOpts.sign = obj.as<bool>();
  }
  if (const sol::object obj = opts->get<sol::object>("backup"); obj.get_type() == sol::type::boolean) {
    writeOpts.backup = obj.as<bool>();
  }
  std::int64_t numVal = 0;
  if (TryLuaNumberToInt64(opts->get<sol::object>("max_backups"), numVal)) {
    writeOpts.maxBackups = static_cast<int>(std::clamp<std::int64_t>(numVal, 0, 64));
  }
  if (TryLuaNumberToInt64(opts->get<sol::object>("schema_version"), numVal)) {
    const std::int64_t clamped =
        std::clamp<std::int64_t>(numVal, 0, static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max()));
    writeOpts.schemaVersion = static_cast<std::uint32_t>(clamped);
  }
  if (TryLuaNumberToInt64(opts->get<sol::object>("timestamp_utc"), numVal) && numVal >= 0) {
    writeOpts.timestampUtc = static_cast<std::uint64_t>(numVal);
  }
  if (const sol::object obj = opts->get<sol::object>("key"); obj.get_type() == sol::type::string) {
    writeOpts.key = octarine::crypto::DeriveKey256(obj.as<std::string>());
  }
  return writeOpts;
}

bool EncodeOptionalMetaOpt(const octarine::LuaTableSaveCodec& codec, const sol::optional<sol::table>& opts,
                           std::string& outMetaText, std::string& outError) {
  if (!opts.has_value()) return true;
  const sol::object metaObj = opts->get<sol::object>("meta");
  if (!metaObj.valid() || metaObj == sol::lua_nil) return true;
  if (metaObj.get_type() != sol::type::table) {
    outError = "meta option must be a table";
    return false;
  }
  return codec.Encode(metaObj.as<sol::table>(), outMetaText, &outError);
}

std::tuple<bool, sol::optional<std::string>> WriteSave(LuaBindingContext& ctx, const std::string& relativePath,
                                                       const sol::table& data, const sol::optional<sol::table>& opts,
                                                       sol::this_state s) {
  try {
    std::optional<octarine::SaveStore> scratch;
    const octarine::SaveStore* store = ResolveSaveStore(ctx, scratch);
    const octarine::LuaTableSaveCodec codec(sol::state_view{s});

    std::string payloadText;
    std::string serErr;
    if (!codec.Encode(data, payloadText, &serErr)) {
      Logger::Error("storage.write_save: " + relativePath + ": " + serErr);
      return {false, serErr};
    }

    std::string metaText;
    if (!EncodeOptionalMetaOpt(codec, opts, metaText, serErr)) {
      Logger::Error("storage.write_save: meta serialization failed for " + relativePath + ": " + serErr);
      return {false, serErr};
    }

    const octarine::SaveWriteOptions writeOpts = ParseWriteSaveOptions(opts);
    const octarine::SaveWriteResult res = store->WriteSave(relativePath, payloadText, metaText, writeOpts);
    if (!res.ok) {
      return {false, res.errorMessage};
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

std::optional<std::uint32_t> TryGetUint32Opt(const sol::optional<sol::table>& opts, const char* key) {
  if (!opts.has_value()) return std::nullopt;
  std::int64_t val = 0;
  if (!TryLuaNumberToInt64(opts->get<sol::object>(key), val) || val < 0) return std::nullopt;
  return static_cast<std::uint32_t>(std::min<std::int64_t>(val, std::numeric_limits<std::uint32_t>::max()));
}

octarine::SaveReadOptions ParseReadSaveOptions(const sol::optional<sol::table>& opts) {
  octarine::SaveReadOptions readOpts;
  readOpts.useBackup = GetBoolOpt(opts, "use_backup", true);
  readOpts.allowBackupOnUnsupportedVersion = GetBoolOpt(opts, "allow_backup_on_unsupported_version", false);
  readOpts.quarantineOnCorrupt = GetBoolOpt(opts, "quarantine_on_corrupt", false);
  readOpts.quiet = GetBoolOpt(opts, "quiet", false);
  if (!opts.has_value()) return readOpts;

  if (const sol::object obj = opts->get<sol::object>("require_signature"); obj.get_type() == sol::type::boolean) {
    readOpts.requireSignature = obj.as<bool>();
  }
  if (const sol::object obj = opts->get<sol::object>("key"); obj.get_type() == sol::type::string) {
    readOpts.key = octarine::crypto::DeriveKey256(obj.as<std::string>());
  }
  std::int64_t maxBytes = 0;
  if (TryLuaNumberToInt64(opts->get<sol::object>("max_bytes"), maxBytes)) {
    readOpts.maxUncompressedBytes = static_cast<std::size_t>(
        std::clamp<std::int64_t>(maxBytes, 1, static_cast<std::int64_t>(octarine::kMaxConfigurableSaveBytes)));
  }
  readOpts.minSchemaVersion = TryGetUint32Opt(opts, "min_schema_version");
  readOpts.maxSchemaVersion = TryGetUint32Opt(opts, "max_schema_version");
  return readOpts;
}

sol::table BuildReadSuccessInfo(sol::state_view& lua, const octarine::SaveReadResult& res,
                                const sol::optional<sol::table>& decodedMeta) {
  sol::table info = lua.create_table();
  info["ok"] = true;
  info["path"] = res.path;
  info["loaded_path"] = res.loadedPath;
  info["schema_version"] = static_cast<lua_Integer>(res.header.schemaVersion);
  info["envelope_version"] = static_cast<lua_Integer>(res.header.envelopeVersion);
  info["timestamp_utc"] = static_cast<lua_Integer>(res.header.timestampUtc);
  info["compressed"] = (res.header.flags & octarine::kSaveFlagCompressed) != 0;
  info["signed"] = (res.header.flags & octarine::kSaveFlagKeyedMac) != 0;
  info["recovered_from_backup"] = res.recoveredFromBackup;
  if (res.recoveredFromBackup && res.primaryError.has_value()) {
    info["primary_error"] = octarine::SaveErrorCodeToString(*res.primaryError);
    info["primary_error_message"] = res.primaryErrorMessage;
  }
  if (decodedMeta.has_value()) {
    info["meta"] = *decodedMeta;
  }
  return info;
}

std::tuple<sol::optional<sol::table>, sol::table> ReadSave(LuaBindingContext& ctx, const std::string& relativePath,
                                                           const sol::optional<sol::table>& opts, sol::this_state s) {
  sol::state_view lua(s);
  try {
    std::optional<octarine::SaveStore> scratch;
    const octarine::SaveStore* store = ResolveSaveStore(ctx, scratch);
    const octarine::SaveReadOptions readOpts = ParseReadSaveOptions(opts);

    octarine::LuaTableSaveCodecOptions payloadCodecOpts;
    payloadCodecOpts.limits.maxBytes = readOpts.maxUncompressedBytes.value_or(store->Defaults().maxUncompressedBytes);
    const octarine::LuaTableSaveCodec payloadCodec(lua, std::move(payloadCodecOpts));

    octarine::LuaTableSaveCodecOptions metaCodecOpts;
    metaCodecOpts.limits.maxBytes = store->Defaults().maxMetaBytes;
    const octarine::LuaTableSaveCodec metaCodec(lua, std::move(metaCodecOpts));

    sol::table decodedData;
    sol::optional<sol::table> decodedMeta;
    const octarine::SaveReadResult res = store->ReadSaveWithDecoder(
        relativePath, readOpts,
        [&](std::string_view payloadBytes, std::string_view metaBytes, const octarine::SaveEnvelopeHeader& /*hdr*/,
            bool /*isRawFallback*/, octarine::SaveErrorCode& outCode, std::string& outMsg) {
          sol::table dataTbl;
          if (!payloadCodec.DecodeWithCode(payloadBytes, dataTbl, outCode, outMsg)) {
            return false;
          }
          decodedData = std::move(dataTbl);
          decodedMeta.reset();
          if (!metaBytes.empty()) {
            sol::table metaTbl;
            octarine::SaveErrorCode unusedCode = octarine::SaveErrorCode::Ok;
            std::string unusedMsg;
            if (metaCodec.DecodeWithCode(metaBytes, metaTbl, unusedCode, unusedMsg)) {
              decodedMeta = std::move(metaTbl);
            } else {
              // Hybrid C++/Lua saves may carry binary metadata; tolerate and warn instead of failing the load.
              Logger::Warn("storage.read_save: skipping non-Lua metadata in " + relativePath + ": " + unusedMsg);
            }
          }
          return true;
        });

    if (res.ok) {
      return {decodedData, BuildReadSuccessInfo(lua, res, decodedMeta)};
    }

    sol::table errTable =
        MakeErrorTable(lua, octarine::SaveErrorCodeToString(res.error), res.errorMessage, relativePath);
    if (res.error != octarine::SaveErrorCode::NotFound) {
      errTable["attempted"] = BuildAttemptedTable(lua, res.attempted);
      if (readOpts.quarantineOnCorrupt && !res.quarantined.empty()) {
        errTable["quarantined"] = BuildStringArrayTable(lua, res.quarantined);
      }
    }
    return {sol::nullopt, errTable};
  } catch (const std::exception& e) {
    Logger::Error("storage.read_save: " + relativePath + ": " + e.what());
    return {sol::nullopt, MakeErrorTable(lua, "io_error", e.what(), relativePath)};
  } catch (...) {
    Logger::Error("storage.read_save: " + relativePath + ": unknown exception");
    return {sol::nullopt, MakeErrorTable(lua, "io_error", "unknown exception during read_save", relativePath)};
  }
}

std::tuple<sol::optional<sol::table>, sol::table> PeekSaveMeta(LuaBindingContext& ctx, const std::string& relativePath,
                                                               const sol::optional<sol::table>& opts,
                                                               sol::this_state s) {
  sol::state_view lua(s);
  try {
    std::optional<octarine::SaveStore> scratch;
    const octarine::SaveStore* store = ResolveSaveStore(ctx, scratch);

    octarine::SavePeekOptions peekOpts;
    std::int64_t maxMeta = 0;
    if (opts.has_value() && TryLuaNumberToInt64(opts->get<sol::object>("max_meta_bytes"), maxMeta)) {
      peekOpts.maxMetaBytes = static_cast<std::size_t>(std::max<std::int64_t>(64, maxMeta));
    }

    const octarine::SavePeekResult res = store->PeekSaveMeta(relativePath, peekOpts);
    if (!res.ok) {
      return {sol::nullopt,
              MakeErrorTable(lua, octarine::SaveErrorCodeToString(res.error), res.errorMessage, relativePath)};
    }

    sol::table metaTable = lua.create_table();
    if (res.hasMeta) {
      octarine::LuaTableSaveCodecOptions metaCodecOpts;
      metaCodecOpts.limits.maxBytes = peekOpts.maxMetaBytes.value_or(store->Defaults().maxMetaBytes);
      const octarine::LuaTableSaveCodec metaCodec(lua, std::move(metaCodecOpts));
      octarine::SaveErrorCode code = octarine::SaveErrorCode::Ok;
      std::string parseErr;
      if (!metaCodec.DecodeWithCode(res.metaBytes, metaTable, code, parseErr)) {
        return {sol::nullopt, MakeErrorTable(lua, "corrupt", parseErr, relativePath)};
      }
    }

    sol::table info = lua.create_table();
    info["ok"] = true;
    info["path"] = relativePath;
    info["has_meta"] = res.hasMeta;
    info["schema_version"] = static_cast<lua_Integer>(res.header.schemaVersion);
    info["envelope_version"] = static_cast<lua_Integer>(res.header.envelopeVersion);
    info["timestamp_utc"] = static_cast<lua_Integer>(res.header.timestampUtc);
    info["compressed"] = (res.header.flags & octarine::kSaveFlagCompressed) != 0;
    info["signed"] = (res.header.flags & octarine::kSaveFlagKeyedMac) != 0;
    info["uncompressed_size"] = static_cast<lua_Integer>(res.header.uncompressedSize);
    info["compressed_size"] = static_cast<lua_Integer>(res.header.compressedSize);
    return {metaTable, info};
  } catch (const std::exception& e) {
    return {sol::nullopt, MakeErrorTable(lua, "io_error", e.what(), relativePath)};
  } catch (...) {
    return {sol::nullopt, MakeErrorTable(lua, "io_error", "unknown exception during peek_save_meta", relativePath)};
  }
}

sol::table BuildSaveItemRow(sol::state_view& lua, const octarine::LuaTableSaveCodec& metaCodec,
                            const octarine::SaveListEntry& it, bool peekMeta) {
  sol::table row = lua.create_table();
  row["name"] = it.name;
  row["path"] = it.path;
  row["valid"] = it.valid;
  row["size_bytes"] = static_cast<lua_Integer>(it.sizeBytes);
  row["timestamp_utc"] = static_cast<lua_Integer>(it.timestampUtc);
  row["schema_version"] = static_cast<lua_Integer>(it.schemaVersion);
  if (!it.valid && it.error != octarine::SaveErrorCode::Ok) {
    row["error"] = octarine::SaveErrorCodeToString(it.error);
    return row;
  }
  if (!it.valid || !peekMeta) return row;

  sol::table metaTbl = lua.create_table();
  if (!it.hasMeta) {
    row["meta"] = metaTbl;
    return row;
  }
  octarine::SaveErrorCode unusedCode = octarine::SaveErrorCode::Ok;
  std::string parseErr;
  if (metaCodec.DecodeWithCode(it.metaBytes, metaTbl, unusedCode, parseErr)) {
    row["meta"] = metaTbl;
  } else {
    row["valid"] = false;
    row["error"] = "corrupt";
  }
  return row;
}

sol::table ListSaves(LuaBindingContext& ctx, const std::string& dirRel, const sol::optional<sol::table>& opts,
                     sol::this_state s) {
  sol::state_view lua(s);
  sol::table out = lua.create_table();
  try {
    std::optional<octarine::SaveStore> scratch;
    const octarine::SaveStore* store = ResolveSaveStore(ctx, scratch);

    octarine::SaveListOptions listOpts;
    listOpts.peekMeta = GetBoolOpt(opts, "peek_meta", false);
    const std::string sortBy = GetStringOpt(opts, "sort_by", "name_asc");
    listOpts.sortOrder =
        (sortBy == "timestamp_desc") ? octarine::SaveSortOrder::TimestampDesc : octarine::SaveSortOrder::NameAsc;

    const auto items = store->ListSaves(dirRel, listOpts);
    octarine::LuaTableSaveCodecOptions metaCodecOpts;
    metaCodecOpts.limits.maxBytes = store->Defaults().maxMetaBytes;
    const octarine::LuaTableSaveCodec metaCodec(lua, std::move(metaCodecOpts));

    for (std::size_t i = 0; i < items.size(); ++i) {
      out[i + 1] = BuildSaveItemRow(lua, metaCodec, items[i], listOpts.peekMeta);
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
    std::optional<octarine::SaveStore> scratch;
    return ResolveSaveStore(ctx, scratch)->RemoveSave(relativePath);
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
    std::optional<octarine::SaveStore> scratch;
    const octarine::SaveWriteResult res = ResolveSaveStore(ctx, scratch)->CopySave(srcPath, dstPath);
    if (!res.ok) {
      return {false, res.errorMessage};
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
  LuaSchemaRegistry::SetFunction(storage, "storage", "write_table",
                                 [&ctx](const std::string& path, const sol::table& value, sol::this_state s) -> bool {
                                   return WriteTable(ctx, path, value, s);
                                 });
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
      [&ctx](const std::string& path, const sol::table& data, const sol::optional<sol::table>& opts, sol::this_state s)
          -> std::tuple<bool, sol::optional<std::string>> { return WriteSave(ctx, path, data, opts, s); });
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
