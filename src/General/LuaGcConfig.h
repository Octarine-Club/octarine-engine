#pragma once

#include <array>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <sol/sol.hpp>
#include <string>
#include <string_view>

#include "General/EnvVar.h"
#include "General/Logger.h"

namespace octarine {

enum class LuaGcMode : std::uint8_t {
  Generational = 0,
  Incremental = 1,
};

struct LuaGcConfigResult {
  LuaGcMode mode = LuaGcMode::Generational;
  bool modeFromEnv = false;
  bool modeInvalid = false;
  std::array<int, 3> params{0, 0, 0};
  std::size_t paramCount = 0;
  bool paramsInvalid = false;
  std::string warning;
};

namespace detail {

[[nodiscard]] inline std::string_view TrimAsciiWhitespace(std::string_view sv) noexcept {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())) != 0) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())) != 0) {
    sv.remove_suffix(1);
  }
  return sv;
}

[[nodiscard]] inline std::string ToLowerAscii(const std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (const char ch : sv) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return out;
}

struct LuaGcParamBounds {
  int paramId;
  const char* name;
  int minVal;
  int maxVal;
};

[[nodiscard]] inline std::array<LuaGcParamBounds, 3> GetLuaGcParamBounds(const LuaGcMode mode) noexcept {
  if (mode == LuaGcMode::Incremental) {
    return {{
        {LUA_GCPPAUSE, "pause", 1, 10000},
        {LUA_GCPSTEPMUL, "stepmul", 1, 10000},
        {LUA_GCPSTEPSIZE, "stepsize", 1, 100000},
    }};
  }
  return {{
      {LUA_GCPMINORMUL, "minormul", 1, 1000},
      {LUA_GCPMAJORMINOR, "majorminor", 1, 1000},
      {LUA_GCPMINORMAJOR, "minormajor", 1, 1000},
  }};
}

[[nodiscard]] inline bool ParseStrictIntToken(const std::string_view rawToken, int& outValue) noexcept {
  const std::string_view token = TrimAsciiWhitespace(rawToken);
  if (token.empty()) {
    return false;
  }
  int parsed = 0;
  const char* begin = token.data();
  const char* end = token.data() + token.size();
  const auto [ptr, ec] = std::from_chars(begin, end, parsed);
  if (ec != std::errc{} || ptr != end) {
    return false;
  }
  outValue = parsed;
  return true;
}

inline void ParseLuaGcParamsList(const std::string_view rawParams, LuaGcConfigResult& result) {
  const auto bounds = GetLuaGcParamBounds(result.mode);
  std::size_t pos = 0;
  std::size_t idx = 0;

  while (pos <= rawParams.size()) {
    const std::size_t comma = rawParams.find(',', pos);
    const std::string_view token =
        (comma == std::string_view::npos) ? rawParams.substr(pos) : rawParams.substr(pos, comma - pos);

    if (idx >= result.params.size()) {
      result.paramsInvalid = true;
      result.paramCount = 0;
      result.warning =
          "OCTARINE_LUA_GC_PARAMS: too many parameters (expected 1-3 comma-separated integers); "
          "falling back to defaults.";
      return;
    }

    int value = 0;
    if (!ParseStrictIntToken(token, value)) {
      result.paramsInvalid = true;
      result.paramCount = 0;
      result.warning =
          "OCTARINE_LUA_GC_PARAMS: invalid integer token '" + std::string(token) + "'; falling back to defaults.";
      return;
    }

    const auto& spec = bounds[idx];
    if (value < spec.minVal || value > spec.maxVal) {
      result.paramsInvalid = true;
      result.paramCount = 0;
      result.warning = "OCTARINE_LUA_GC_PARAMS: parameter '" + std::string(spec.name) + "' value " +
                       std::to_string(value) + " out of range [" + std::to_string(spec.minVal) + ", " +
                       std::to_string(spec.maxVal) + "]; falling back to defaults.";
      return;
    }

    result.params[idx] = value;
    ++idx;

    if (comma == std::string_view::npos) {
      break;
    }
    pos = comma + 1;
  }

  result.paramCount = idx;
}

}  // namespace detail

[[nodiscard]] inline LuaGcConfigResult ParseLuaGcConfig(const std::optional<std::string>& modeOpt,
                                                        const std::optional<std::string>& paramsOpt) {
  LuaGcConfigResult result{};

  if (modeOpt.has_value()) {
    const std::string_view trimmed = detail::TrimAsciiWhitespace(*modeOpt);
    if (!trimmed.empty()) {
      const std::string lower = detail::ToLowerAscii(trimmed);
      if (lower == "gen" || lower == "generational") {
        result.mode = LuaGcMode::Generational;
        result.modeFromEnv = true;
      } else if (lower == "inc" || lower == "incremental") {
        result.mode = LuaGcMode::Incremental;
        result.modeFromEnv = true;
      } else {
        result.mode = LuaGcMode::Generational;
        result.modeInvalid = true;
        result.warning = "OCTARINE_LUA_GC_MODE: unrecognized mode '" + std::string(trimmed) +
                         "' (expected 'gen' or 'inc'); falling back to default generational mode.";
        return result;
      }
    }
  }

  if (paramsOpt.has_value()) {
    const std::string_view trimmedParams = detail::TrimAsciiWhitespace(*paramsOpt);
    if (!trimmedParams.empty()) {
      detail::ParseLuaGcParamsList(trimmedParams, result);
    }
  }

  return result;
}

inline bool ApplyLuaGcConfig(lua_State* L, const LuaGcConfigResult& cfg) {
  if (L == nullptr) {
    return false;
  }

  lua_gc(L, cfg.mode == LuaGcMode::Incremental ? LUA_GCINC : LUA_GCGEN);

  if (!cfg.paramsInvalid && cfg.paramCount > 0) {
    const auto bounds = detail::GetLuaGcParamBounds(cfg.mode);
    for (std::size_t i = 0; i < cfg.paramCount && i < bounds.size(); ++i) {
      lua_gc(L, LUA_GCPARAM, bounds[i].paramId, cfg.params[i]);
    }
  }

  return !cfg.modeInvalid && !cfg.paramsInvalid;
}

inline void ConfigureLuaGcFromEnv(lua_State* L) {
  if (L == nullptr) {
    return;
  }
  // Mark the lua_State* in LUA_REGISTRYINDEX so calling ConfigureLuaGcFromEnv from both Game()
  // and engine_bootstrap::InstallCoreSingletons() configures and logs only once per VM.
  static constexpr char kConfiguredSentinelKey = 0;
  lua_rawgetp(L, LUA_REGISTRYINDEX, &kConfiguredSentinelKey);
  const bool alreadyConfigured = lua_toboolean(L, -1) != 0;
  lua_pop(L, 1);
  if (alreadyConfigured) {
    return;
  }
  lua_pushboolean(L, 1);
  lua_rawsetp(L, LUA_REGISTRYINDEX, &kConfiguredSentinelKey);
#ifdef OCTARINE_SHIPPED
  lua_gc(L, LUA_GCGEN);
#else
  const auto modeOpt = GetEnvOpt("OCTARINE_LUA_GC_MODE");
  const auto paramsOpt = GetEnvOpt("OCTARINE_LUA_GC_PARAMS");
  const LuaGcConfigResult cfg = ParseLuaGcConfig(modeOpt, paramsOpt);
  if (!cfg.warning.empty()) {
    Logger::Warn(cfg.warning);
  }
  ApplyLuaGcConfig(L, cfg);
  if (cfg.modeFromEnv || cfg.paramCount > 0) {
    std::string msg = "Lua GC configured from env: mode=";
    msg += (cfg.mode == LuaGcMode::Incremental) ? "inc" : "gen";
    if (!cfg.paramsInvalid && cfg.paramCount > 0) {
      msg += " params=[";
      for (std::size_t i = 0; i < cfg.paramCount; ++i) {
        if (i > 0) msg += ',';
        msg += std::to_string(cfg.params[i]);
      }
      msg += ']';
    }
    Logger::Info(msg);
  }
#endif
}

}  // namespace octarine
