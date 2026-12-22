#pragma once

#include <algorithm>
#include <sol/sol.hpp>

#include "Components/UIStyleStateComponent.h"
#include "Lua/Bindings/LuaBinding.h"

template <>
struct LuaBinding<UIStyleStateComponent> {
  static constexpr const char* kLuaKey = "ui_style_state";
  static constexpr const char* kUsertypeName = "ui_style_state_component";
  static constexpr bool kAcceptsNonTable = true;

  static UIStylePatch ParsePatch(const sol::object& obj) {
    UIStylePatch patch;
    if (!obj.is<sol::table>()) return patch;
    const auto t = obj.as<sol::table>();
    using namespace LuaComponentHelpers;
    if (t["bg_color"].valid()) patch.SetBg(SafeGetColor(t, "bg_color"));
    if (t["border_color"].valid()) patch.SetBorder(SafeGetColor(t, "border_color"));
    if (t["border_width"].valid()) {
      patch.SetBorderWidth(
          static_cast<std::uint8_t>(std::clamp(SafeGetOptionalValue<int>(t, "border_width", 0), 0, 255)));
    }
    if (t["text_color"].valid()) patch.SetText(SafeGetColor(t, "text_color"));
    if (t["opacity"].valid()) {
      patch.SetOpacity(static_cast<std::uint8_t>(SafeGetOptionalValue<int>(t, "opacity", 255)));
    }
    return patch;
  }

  static UIStyleStateComponent fromLua(const sol::object& data) {
    UIStyleStateComponent st;
    if (!data.is<sol::table>()) return st;
    const auto t = data.as<sol::table>();
    st.hover = ParsePatch(t.get<sol::object>("hover"));
    st.press = ParsePatch(t.get<sol::object>("press"));
    st.focus = ParsePatch(t.get<sol::object>("focus"));
    st.checked = ParsePatch(t.get<sol::object>("checked"));
    st.checkedHover = ParsePatch(t.get<sol::object>("checked_hover"));
    if (st.checkedHover.flags == 0) st.checkedHover = ParsePatch(t.get<sol::object>("checkedHover"));
    st.checkedPress = ParsePatch(t.get<sol::object>("checked_press"));
    if (st.checkedPress.flags == 0) st.checkedPress = ParsePatch(t.get<sol::object>("checkedPress"));
    st.disabled = ParsePatch(t.get<sol::object>("disabled"));
    return st;
  }

  static void bindUsertype(sol::state& lua) {
    lua.new_usertype<UIStylePatch>("ui_style_patch", sol::no_constructor, "bg_color", &UIStylePatch::bgColor,
                                   "border_color", &UIStylePatch::borderColor, "border_width",
                                   &UIStylePatch::borderWidth, "text_color", &UIStylePatch::textColor, "opacity",
                                   &UIStylePatch::opacity, "flags", &UIStylePatch::flags);
    lua.new_usertype<UIStyleStateComponent>(
        kUsertypeName, sol::no_constructor, "hover", &UIStyleStateComponent::hover, "press",
        &UIStyleStateComponent::press, "focus", &UIStyleStateComponent::focus, "checked",
        &UIStyleStateComponent::checked, "checked_hover", &UIStyleStateComponent::checkedHover, "checked_press",
        &UIStyleStateComponent::checkedPress, "disabled", &UIStyleStateComponent::disabled);
  }
};
