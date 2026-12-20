#pragma once

#include <cstddef>
#include <cstdint>
#include <sol/sol.hpp>
#include <string>
#include <string_view>
#include <utility>

#include "General/SaveStore.h"
#include "Lua/LuaTableSerializer.h"

namespace octarine {

struct LuaTableSaveCodecOptions {
  bool allowSandboxFallback{false};
  std::string chunkName{"@save"};
  lua_table_serializer::DeserializeLimits limits{};
  int fallbackInstructionLimit{2'000'000};
  std::size_t fallbackAllocLimitBytes{64ULL * 1024ULL * 1024ULL};
};

// SaveCodec adapter for canonical Lua table documents ("return { ... }\n").
// Defaults to zero-VM pure-data parsing via lua_table_serializer::Deserialize; optionally falls
// back to a strictly bounded, metatable-suppressed Lua sandbox when allowSandboxFallback is true.
class LuaTableSaveCodec {
 public:
  explicit LuaTableSaveCodec(sol::state_view lua, LuaTableSaveCodecOptions opts = {}) noexcept
      : lua_(std::move(lua)), opts_(std::move(opts)) {}
  explicit LuaTableSaveCodec(sol::state& lua, LuaTableSaveCodecOptions opts = {}) noexcept
      : lua_(lua.lua_state()), opts_(std::move(opts)) {}
  explicit LuaTableSaveCodec(lua_State* L, LuaTableSaveCodecOptions opts = {}) noexcept
      : lua_(L), opts_(std::move(opts)) {}

  [[nodiscard]] bool Encode(const sol::table& value, std::string& outBytes, std::string* outError = nullptr) const;

  [[nodiscard]] bool Decode(std::string_view bytes, std::uint32_t schemaVersion, sol::table& outTable,
                            std::string* outError = nullptr) const;

  [[nodiscard]] bool DecodeWithCode(std::string_view bytes, sol::table& outTable, SaveErrorCode& outCode,
                                    std::string& outError) const;

 private:
  sol::state_view lua_;
  LuaTableSaveCodecOptions opts_{};
};

}  // namespace octarine
