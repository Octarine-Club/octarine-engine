#include "Lua/LuaTableSaveCodec.h"

#include <cstddef>
#include <string>
#include <string_view>

namespace octarine {

namespace {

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
    if (delta > st->limit || st->netAllocated > st->limit - delta) {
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

bool ReadLuaTableFallbackSandbox(lua_State* L, std::string_view text, const LuaTableSaveCodecOptions& opts,
                                 sol::table& outTable, SaveErrorCode& outCode, std::string& outMsg) {
  if (text.size() > opts.limits.maxBytes) {
    outCode = SaveErrorCode::TooLarge;
    outMsg = "plain Lua table exceeds max byte limit";
    return false;
  }
  sol::state_view lua(L);
  ScopedStringMetatableSuppress strMtGuard(L);
  // Create the sandbox environment before installing the allocator cap so unprotected Lua C API
  // allocations cannot panic with LUA_ERRMEM if the chunk exhausts the budget.
  sol::environment env(lua, sol::create);

  sol::load_result chunk = [&]() {
    ScopedLuaAllocLimit allocGuard(L, opts.fallbackAllocLimitBytes);
    return lua.load(text, opts.chunkName, sol::load_mode::text);
  }();
  if (!chunk.valid()) {
    const sol::error err = chunk;
    outCode = SaveErrorCode::Corrupt;
    outMsg = err.what();
    return false;
  }

  auto fn = chunk.get<sol::protected_function>();
  sol::set_environment(env, fn);

  sol::protected_function_result result = [&]() {
    ScopedLuaAllocLimit allocGuard(L, opts.fallbackAllocLimitBytes);
    ScopedLuaInstructionLimit instrGuard(L, opts.fallbackInstructionLimit);
    return fn();
  }();

  if (!result.valid()) {
    const sol::error err = result;
    outMsg = err.what();
    outCode = (outMsg.find("instruction limit") != std::string::npos) ? SaveErrorCode::Timeout : SaveErrorCode::Corrupt;
    return false;
  }
  const auto value = result.get<sol::object>();
  if (value.get_type() != sol::type::table) {
    outCode = SaveErrorCode::Corrupt;
    outMsg = "file did not return a table";
    return false;
  }
  outTable = value.as<sol::table>();
  outCode = SaveErrorCode::Ok;
  return true;
}

}  // namespace

bool LuaTableSaveCodec::Encode(const sol::table& value, std::string& outBytes, std::string* outError) const {
  outBytes = "return ";
  std::string localErr;
  std::string* errPtr = (outError != nullptr) ? outError : &localErr;
  if (!lua_table_serializer::Serialize(value, outBytes, errPtr)) {
    outBytes.clear();
    return false;
  }
  outBytes += '\n';
  return true;
}

bool LuaTableSaveCodec::Decode(std::string_view bytes, std::uint32_t /*schemaVersion*/, sol::table& outTable,
                               std::string* outError) const {
  SaveErrorCode unusedCode = SaveErrorCode::Ok;
  std::string localErr;
  std::string* errPtr = (outError != nullptr) ? outError : &localErr;
  return DecodeWithCode(bytes, outTable, unusedCode, *errPtr);
}

bool LuaTableSaveCodec::DecodeWithCode(std::string_view bytes, sol::table& outTable, SaveErrorCode& outCode,
                                       std::string& outError) const {
  if (lua_table_serializer::Deserialize(lua_, bytes, outTable, &outError, opts_.limits)) {
    outCode = SaveErrorCode::Ok;
    return true;
  }
  if (!opts_.allowSandboxFallback) {
    outCode = (bytes.size() > opts_.limits.maxBytes) ? SaveErrorCode::TooLarge : SaveErrorCode::Corrupt;
    return false;
  }
  return ReadLuaTableFallbackSandbox(lua_.lua_state(), bytes, opts_, outTable, outCode, outError);
}

}  // namespace octarine
