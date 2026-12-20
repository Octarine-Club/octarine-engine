#pragma once

#include <algorithm>
#include <cstdint>
#include <sol/sol.hpp>
#include <string>
#include <string_view>

#include "Components/SquarePrimitiveComponent.h"
#include "General/BlendMode.h"
#include "Lua/Bindings/LuaBinding.h"

template <>
struct LuaBinding<SquarePrimitiveComponent> {
  static constexpr const char* kLuaKey = "square";
  static constexpr const char* kUsertypeName = "square_primitive_component";

  static SquarePrimitiveComponent fromLua(const sol::object& data) {
    const auto t = data.as<sol::table>();
    using namespace LuaComponentHelpers;
    const glm::vec2 position = SafeGetVec2(t, "position");
    const auto layer = SafeGetOptionalValue<int>(t, "layer", 1);
    const auto width = SafeGetOptionalValue<float>(t, "width", 0.0f);
    const auto height = SafeGetOptionalValue<float>(t, "height", 0.0f);
    const octarine::Color color = SafeGetColor(t, "color");
    const auto fixed = SafeGetOptionalValue<bool>(t, "fixed", SafeGetOptionalValue<bool>(t, "is_fixed", false));
    SquarePrimitiveComponent square(position, layer, width, height, color, fixed);
    square.blendMode = octarine::BlendModeFromString(SafeGetOptionalValue<std::string>(t, "blend_mode", "blend"));
    square.borderThickness = SafeGetOptionalValue<float>(t, "border_thickness", 0.0f);
    if (t["border_color"].valid()) {
      square.borderColor = SafeGetColor(t, "border_color", 255, 255, 255, 255);
    }
    if (t["track_color"].valid()) {
      square.trackColor = SafeGetColor(t, "track_color", 0, 0, 0, 0);
    }
    square.cornerRadius = SafeGetOptionalValue<float>(t, "corner_radius", 0.0f);
    square.fillRatio = SafeGetOptionalValue<float>(t, "fill_ratio", 1.0f);
    square.materialId = static_cast<std::uint8_t>(std::clamp(SafeGetOptionalValue<int>(t, "material_id", 0), 0, 255));
    return square;
  }

  static void bindUsertype(sol::state& lua) {
    lua.new_usertype<SquarePrimitiveComponent>(
        kUsertypeName, sol::no_constructor, "width", &SquarePrimitiveComponent::width, "height",
        &SquarePrimitiveComponent::height, "color", &SquarePrimitiveComponent::color, "position",
        &SquarePrimitiveComponent::position, "layer", &SquarePrimitiveComponent::layer, "is_fixed",
        &SquarePrimitiveComponent::isFixed, "border_thickness", &SquarePrimitiveComponent::borderThickness,
        "border_color", &SquarePrimitiveComponent::borderColor, "track_color", &SquarePrimitiveComponent::trackColor,
        "corner_radius", &SquarePrimitiveComponent::cornerRadius, "fill_ratio", &SquarePrimitiveComponent::fillRatio,
        "blend_mode",
        sol::property([](const SquarePrimitiveComponent& s) { return octarine::ToString(s.blendMode); },
                      [](SquarePrimitiveComponent& s, const std::string_view mode) {
                        s.blendMode = octarine::BlendModeFromString(mode, s.blendMode);
                      }),
        "material_id",
        sol::property([](const SquarePrimitiveComponent& s) { return static_cast<int>(s.materialId); },
                      [](SquarePrimitiveComponent& s, const int id) {
                        s.materialId = static_cast<std::uint8_t>(std::clamp(id, 0, 255));
                      }));
  }
};
