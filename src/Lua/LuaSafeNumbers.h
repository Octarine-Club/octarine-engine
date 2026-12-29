#pragma once

#include <cmath>
#include <concepts>
#include <cstdint>
#include <limits>
#include <optional>
#include <sol/sol.hpp>
#include <string>
#include <type_traits>
#include <utility>

namespace octarine::lua_safe {

// Safely converts a Lua stack slot at `index` to integral type T without undefined behavior
// on NaN, +/-Inf, or out-of-range doubles (avoiding sol2's unchecked static_cast<T>(lua_Number)
// in unqualified_check_getter when SOL_NO_CHECK_NUMBER_PRECISION=1 is enabled).
template <std::integral T>
  requires(!std::same_as<T, bool>)
[[nodiscard]] inline std::optional<T> TryStackToIntegral(lua_State* L, const int index) noexcept {
  if (lua_type(L, index) != LUA_TNUMBER) {
    return std::nullopt;
  }
  if (lua_isinteger(L, index) != 0) {
    const lua_Integer iv = lua_tointeger(L, index);
    if constexpr (std::is_signed_v<T>) {
      if (iv < static_cast<lua_Integer>(std::numeric_limits<T>::min()) ||
          iv > static_cast<lua_Integer>(std::numeric_limits<T>::max())) {
        return std::nullopt;
      }
      return static_cast<T>(iv);
    } else {
      if (iv < 0) {
        return std::nullopt;
      }
      const auto uv = static_cast<std::uint64_t>(iv);
      if (uv > static_cast<std::uint64_t>(std::numeric_limits<T>::max())) {
        return std::nullopt;
      }
      return static_cast<T>(uv);
    }
  }
  const auto dv = static_cast<double>(lua_tonumber(L, index));
  if (!std::isfinite(dv)) {
    return std::nullopt;
  }
  const double truncVal = std::trunc(dv);
  if constexpr (sizeof(T) >= sizeof(std::int64_t)) {
    if constexpr (std::is_signed_v<T>) {
      constexpr double kMinI64 = -9223372036854775808.0;
      constexpr double kMaxI64Exclusive = 9223372036854775808.0;
      if (truncVal < kMinI64 || truncVal >= kMaxI64Exclusive) {
        return std::nullopt;
      }
      return static_cast<T>(truncVal);
    } else {
      constexpr double kMaxU64Exclusive = 18446744073709551616.0;
      if (truncVal < 0.0 || truncVal >= kMaxU64Exclusive) {
        return std::nullopt;
      }
      return static_cast<T>(truncVal);
    }
  } else {
    const auto lo = static_cast<double>(std::numeric_limits<T>::min());
    const auto hi = static_cast<double>(std::numeric_limits<T>::max());
    if (truncVal < lo || truncVal > hi) {
      return std::nullopt;
    }
    return static_cast<T>(truncVal);
  }
}

template <std::integral T>
  requires(!std::same_as<T, bool>)
[[nodiscard]] inline std::optional<T> TryObjectToIntegral(const sol::object& obj) noexcept {
  if (!obj.valid() || obj.get_type() != sol::type::number) {
    return std::nullopt;
  }
  lua_State* L = obj.lua_state();
  obj.push(L);
  const auto res = TryStackToIntegral<T>(L, -1);
  lua_pop(L, 1);
  return res;
}

template <std::integral T>
  requires(!std::same_as<T, bool>)
[[nodiscard]] inline std::optional<T> ReadOptIntegral(const sol::table& tbl, const char* key) {
  return TryObjectToIntegral<T>(tbl.get<sol::object>(key));
}

template <std::integral T>
  requires(!std::same_as<T, bool>)
[[nodiscard]] inline T ReadIntegralOr(const sol::table& tbl, const char* key, const T fallback) {
  return ReadOptIntegral<T>(tbl, key).value_or(fallback);
}

template <std::integral T>
  requires(!std::same_as<T, bool>)
[[nodiscard]] inline T ReadIntegralOr(const sol::table& tbl, const int key, const T fallback) {
  return TryObjectToIntegral<T>(tbl.get<sol::object>(key)).value_or(fallback);
}

// Strong wrapper for bound function parameters like `sol::optional<SafeInt<int>>`.
// Uses sol2 ADL customization points so NaN, +/-Inf, and out-of-range floats never trigger
// float-cast-overflow UB, while LuaSchemaRegistry still emits the exact `integer` type.
template <std::integral T>
  requires(!std::same_as<T, bool>)
struct SafeInt {
  T value{};

  constexpr SafeInt() = default;
  constexpr explicit SafeInt(T v) noexcept : value(v) {}
  constexpr explicit operator T() const noexcept { return value; }
};

template <typename Handler, std::integral T>
inline bool sol_lua_check(sol::types<SafeInt<T>>, lua_State* L, int index, Handler&& handler,
                          sol::stack::record& tracking) {
  tracking.use(1);
  if (TryStackToIntegral<T>(L, index).has_value()) {
    return true;
  }
  std::forward<Handler>(handler)(L, index, sol::type::number, sol::type_of(L, index),
                                 "expected finite integer in range");
  return false;
}

template <std::integral T>
inline SafeInt<T> sol_lua_get(sol::types<SafeInt<T>>, lua_State* L, int index, sol::stack::record& tracking) {
  tracking.use(1);
  return SafeInt<T>{TryStackToIntegral<T>(L, index).value_or(T{0})};
}

}  // namespace octarine::lua_safe
