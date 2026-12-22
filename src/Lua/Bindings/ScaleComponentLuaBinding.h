#pragma once

#include <sol/sol.hpp>

#include "Components/ScaleComponent.h"
#include "General/Logger.h"
#include "Lua/Bindings/LuaBinding.h"

template <>
struct LuaBinding<ScaleComponent> {
  static constexpr const char* kLuaKey = "scale";
  static constexpr const char* kUsertypeName = "scale_component";
  static constexpr bool kAcceptsNonTable = true;

  static ScaleComponent fromLua(const sol::object& data) {
    float x = 1.0f;
    float y = 1.0f;

    if (data.is<sol::table>()) {
      const auto t = data.as<sol::table>();
      if (t["value"].valid()) {
        const auto vec = LuaComponentHelpers::SafeGetVec2(t, "value", 1.0f, 1.0f);
        x = vec.x;
        y = vec.y;
      } else {
        x = LuaComponentHelpers::SafeGetOptionalValue<float>(t, "x", 1.0f);
        y = LuaComponentHelpers::SafeGetOptionalValue<float>(t, "y", 1.0f);
      }
    } else if (data.is<float>()) {
      const auto val = data.as<float>();
      x = val;
      y = val;
    } else {
      // Silently defaulting to (1, 1) here reads as "my scale did nothing" with nothing to grep
      // for, so name the bad value instead.
      Logger::Warn(
          "scale component expects { x = , y = }, { value = { x = , y = } } or a bare number; "
          "got something else. Defaulting to (1, 1).");
    }

    return ScaleComponent(x, y);
  }

  static void bindUsertype(sol::state& lua) {
    // `scale` is the uniform-scale view: it reads the x axis, so ask is_uniform() before trusting
    // it on an entity that may have been scaled per-axis.
    lua.new_usertype<ScaleComponent>(kUsertypeName, sol::no_constructor, "value", &ScaleComponent::value, "x",
                                     sol::property([](const ScaleComponent& s) { return s.get_x(); },
                                                   [](ScaleComponent& s, float x) { s.set_x(x); }),
                                     "y",
                                     sol::property([](const ScaleComponent& s) { return s.get_y(); },
                                                   [](ScaleComponent& s, float y) { s.set_y(y); }),
                                     "scale",
                                     sol::property([](const ScaleComponent& s) { return s.get_scale(); },
                                                   [](ScaleComponent& s, float scale) { s.set_scale(scale); }),
                                     "is_uniform", &ScaleComponent::is_uniform);
  }
};
