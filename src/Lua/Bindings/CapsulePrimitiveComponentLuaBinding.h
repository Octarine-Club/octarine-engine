#pragma once

#include <algorithm>
#include <cstdint>
#include <sol/sol.hpp>
#include <string>
#include <string_view>

#include "Components/CapsulePrimitiveComponent.h"
#include "General/BlendMode.h"
#include "Lua/Bindings/LuaBinding.h"

template <>
struct LuaBinding<CapsulePrimitiveComponent> {
  static constexpr const char* kLuaKey = "capsule";
  static constexpr const char* kUsertypeName = "capsule_primitive_component";

  static CapsulePrimitiveComponent fromLua(const sol::object& data) {
    const auto t = data.as<sol::table>();
    using namespace LuaComponentHelpers;
    const glm::vec2 start = SafeGetVec2(t, "start");
    const glm::vec2 end = SafeGetVec2(t, "end");
    const auto layer = SafeGetOptionalValue<int>(t, "layer", 1);
    const auto radius = SafeGetOptionalValue<float>(t, "radius", 0.0f);
    const auto thickness = SafeGetOptionalValue<float>(t, "thickness", 1.0f);
    const octarine::Color color = SafeGetColor(t, "color");
    const auto fixed = SafeGetOptionalValue<bool>(t, "fixed", false);
    const auto filled = SafeGetOptionalValue<bool>(t, "filled", true);
    CapsulePrimitiveComponent cap(start, end, layer, radius, color, fixed, filled, thickness);
    cap.blendMode = octarine::BlendModeFromString(SafeGetOptionalValue<std::string>(t, "blend_mode", "blend"));
    cap.fillRatio = SafeGetOptionalValue<float>(t, "fill_ratio", 1.0f);
    cap.materialId = static_cast<std::uint8_t>(std::clamp(SafeGetOptionalValue<int>(t, "material_id", 0), 0, 255));
    return cap;
  }

  static void bindUsertype(sol::state& lua) {
    lua.new_usertype<CapsulePrimitiveComponent>(
        kUsertypeName, sol::no_constructor, "start", &CapsulePrimitiveComponent::start, "end",
        &CapsulePrimitiveComponent::end, "layer", &CapsulePrimitiveComponent::layer, "radius",
        &CapsulePrimitiveComponent::radius, "thickness", &CapsulePrimitiveComponent::thickness, "color",
        &CapsulePrimitiveComponent::color, "is_fixed", &CapsulePrimitiveComponent::isFixed, "filled",
        &CapsulePrimitiveComponent::filled, "fill_ratio", &CapsulePrimitiveComponent::fillRatio, "blend_mode",
        sol::property([](const CapsulePrimitiveComponent& cp) { return octarine::ToString(cp.blendMode); },
                      [](CapsulePrimitiveComponent& cp, const std::string_view mode) {
                        cp.blendMode = octarine::BlendModeFromString(mode, cp.blendMode);
                      }),
        "material_id",
        sol::property([](const CapsulePrimitiveComponent& cp) { return static_cast<int>(cp.materialId); },
                      [](CapsulePrimitiveComponent& cp, const int id) {
                        cp.materialId = static_cast<std::uint8_t>(std::clamp(id, 0, 255));
                      }));
  }
};
