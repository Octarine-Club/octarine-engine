#include "Lua/Bindings/InputSystemLuaBinding.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <glm/glm.hpp>
#include <string>
#include <tuple>

#include "Components/ViewportInfo.h"
#include "ECS/Registry.h"
#include "General/Logger.h"
#include "Lua/LuaSchemaRegistry.h"
#include "Systems/InputSystem.h"

namespace {
using octarine::lua_schema::LuaSchemaRegistry;
int ToMouseButton(const sol::object& btn) {
  if (btn.is<int>()) return btn.as<int>();
  if (btn.is<std::string>()) {
    const std::string name = InputSystem::MakeKey(btn.as<std::string>());
    if (name == "left") return SDL_BUTTON_LEFT;
    if (name == "middle") return SDL_BUTTON_MIDDLE;
    if (name == "right") return SDL_BUTTON_RIGHT;
    if (name == "x1") return SDL_BUTTON_X1;
    if (name == "x2") return SDL_BUTTON_X2;
  }
  return 0;
}

sol::table MakeActionBindingsTable(sol::state_view lua, const InputSystem& system, const std::string& action) {
  sol::table entry = lua.create_table();
  sol::table keys = lua.create_table();
  int keyIdx = 1;
  for (const auto& k : system.GetActionKeyBindings(action)) {
    keys[keyIdx++] = k;
  }
  sol::table gamepad = lua.create_table();
  int padIdx = 1;
  for (const auto& btn : system.GetActionGamepadBindings(action)) {
    gamepad[padIdx++] = btn;
  }
  entry["keys"] = keys;
  entry["gamepad"] = gamepad;
  return entry;
}

template <typename BindFn>
void ApplyBindingList(const sol::object& listOrStr, const std::string& action, const BindFn& bindFn) {
  if (listOrStr.is<std::string>()) {
    bindFn(action, listOrStr.as<std::string>());
    return;
  }
  if (!listOrStr.is<sol::table>()) return;
  const sol::table arr = listOrStr.as<sol::table>();
  const std::size_t count = arr.size();
  for (std::size_t i = 1; i <= count; ++i) {
    const sol::object item = arr.get<sol::object>(i);
    if (item.is<std::string>()) {
      bindFn(action, item.as<std::string>());
    }
  }
}

void ApplyActionSpec(InputSystem& system, const std::string& action, const sol::table& spec) {
  const sol::object keysObj = spec.get<sol::object>("keys");
  if (keysObj.valid() && keysObj != sol::lua_nil) {
    system.UnbindActionKeys(action);
    ApplyBindingList(keysObj, action, [&system](const std::string& a, const std::string& k) { system.BindKey(a, k); });
  }
  const sol::object gamepadObj = spec.get<sol::object>("gamepad");
  if (gamepadObj.valid() && gamepadObj != sol::lua_nil) {
    system.UnbindActionGamepad(action);
    ApplyBindingList(gamepadObj, action,
                     [&system](const std::string& a, const std::string& b) { system.BindGamepad(a, b); });
  }
}

void ApplyBindingsTable(InputSystem& system, const sol::object& tblObj, const sol::optional<sol::table>& opts) {
  if (!tblObj.is<sol::table>()) {
#ifndef OCTARINE_SHIPPED
    Logger::Warn("input.set_bindings expects a table of { action = { keys = {...}, gamepad = {...} } }");
#endif
    return;
  }
  bool merge = false;
  if (opts) {
    if (const sol::object m = opts->get<sol::object>("merge"); m.is<bool>()) {
      merge = m.as<bool>();
    }
  }
  if (!merge) {
    system.ClearAllBindings();
  }
  const sol::table tbl = tblObj.as<sol::table>();
  for (const auto& [k, v] : tbl) {
    if (!k.is<std::string>()) continue;
    const std::string action = k.as<std::string>();
    if (!v.is<sol::table>()) {
#ifndef OCTARINE_SHIPPED
      Logger::Warn("input.set_bindings entry for '" + action + "' is not a table; skipping");
#endif
      continue;
    }
    ApplyActionSpec(system, action, v.as<sol::table>());
  }
}
void BindActionAndGamepadApi(sol::table& input, InputSystem& system) {
  LuaSchemaRegistry::SetFunction(input, "input", "bind", [&system](const std::string& action, const std::string& key) {
    system.Bind(action, key);
  });
  LuaSchemaRegistry::SetFunction(input, "input", "unbind",
                                 [&system](const std::string& action, sol::optional<std::string> key) {
                                   if (key)
                                     system.Unbind(action, *key);
                                   else
                                     system.UnbindAction(action);
                                 });
  LuaSchemaRegistry::SetFunction(
      input, "input", "bind_key",
      [&system](const std::string& action, const std::string& key) { system.BindKey(action, key); });
  LuaSchemaRegistry::SetFunction(input, "input", "unbind_key",
                                 [&system](const std::string& action, sol::optional<std::string> key) {
                                   if (key)
                                     system.UnbindKey(action, *key);
                                   else
                                     system.UnbindActionKeys(action);
                                 });
  LuaSchemaRegistry::SetFunction(
      input, "input", "bind_gamepad",
      [&system](const std::string& action, const std::string& button) { system.BindGamepad(action, button); });
  LuaSchemaRegistry::SetFunction(input, "input", "unbind_gamepad",
                                 [&system](const std::string& action, sol::optional<std::string> button) {
                                   if (button)
                                     system.UnbindGamepad(action, *button);
                                   else
                                     system.UnbindActionGamepad(action);
                                 });
  LuaSchemaRegistry::SetFunction(input, "input", "set_bindings",
                                 [&system](const sol::object& tbl, const sol::optional<sol::table>& opts) {
                                   ApplyBindingsTable(system, tbl, opts);
                                 });
  LuaSchemaRegistry::SetFunction(input, "input", "get_bindings",
                                 [&system](sol::optional<std::string> action, sol::this_state s) -> sol::table {
                                   sol::state_view luaView(s);
                                   if (action) return MakeActionBindingsTable(luaView, system, *action);
                                   sol::table all = luaView.create_table();
                                   for (const auto& name : system.GetBoundActions()) {
                                     all[name] = MakeActionBindingsTable(luaView, system, name);
                                   }
                                   return all;
                                 });
  LuaSchemaRegistry::SetFunction(input, "input", "is_action_down",
                                 [&system](const std::string& a) { return system.IsActionDown(a); });
  LuaSchemaRegistry::SetFunction(input, "input", "is_action_pressed",
                                 [&system](const std::string& a) { return system.IsActionPressed(a); });
  LuaSchemaRegistry::SetFunction(input, "input", "is_action_released",
                                 [&system](const std::string& a) { return system.IsActionReleased(a); });
}

void BindGamepadAndCallbackApi(sol::table& input, InputSystem& system) {
  LuaSchemaRegistry::SetFunction(input, "input", "is_gamepad_down",
                                 [&system](const std::string& btn) { return system.IsGamepadButtonDown(btn); });
  LuaSchemaRegistry::SetFunction(input, "input", "is_gamepad_pressed",
                                 [&system](const std::string& btn) { return system.IsGamepadButtonPressed(btn); });
  LuaSchemaRegistry::SetFunction(input, "input", "is_gamepad_released",
                                 [&system](const std::string& btn) { return system.IsGamepadButtonReleased(btn); });
  LuaSchemaRegistry::SetFunction(input, "input", "is_gamepad_connected",
                                 [&system]() { return system.IsGamepadConnected(); });
  LuaSchemaRegistry::SetFunction(input, "input", "gamepad_axis",
                                 [&system](const std::string& axis, const sol::optional<float> deadzone) {
                                   return system.GamepadAxis(axis, deadzone.value_or(0.15f));
                                 });
  LuaSchemaRegistry::SetFunction(input, "input", "gamepad_stick",
                                 [&system](const std::string& stick, const sol::optional<float> deadzone) {
                                   return system.GamepadStick(stick, deadzone.value_or(0.18f));
                                 });
  LuaSchemaRegistry::SetFunction(
      input, "input", "gamepad_stick_xy",
      [&system](const std::string& stick, const sol::optional<float> deadzone) -> std::tuple<float, float> {
        const glm::vec2 v = system.GamepadStick(stick, deadzone.value_or(0.18f));
        return {v.x, v.y};
      });
  LuaSchemaRegistry::SetFunction(
      input, "input", "rumble", [&system](const float lowFreq, const float highFreq, const int durationMs) -> bool {
        return system.Rumble(lowFreq, highFreq, static_cast<Uint32>(std::max(0, durationMs)));
      });
  LuaSchemaRegistry::SetFunction(
      input, "input", "rumble_triggers", [&system](const float left, const float right, const int durationMs) -> bool {
        return system.RumbleTriggers(left, right, static_cast<Uint32>(std::max(0, durationMs)));
      });
  LuaSchemaRegistry::SetFunction(input, "input", "get_gamepad_type",
                                 [&system]() -> std::string { return system.GetGamepadType(); });
  LuaSchemaRegistry::SetFunction(input, "input", "get_button_label", [&system](const std::string& btn) -> std::string {
    return system.GetButtonLabel(btn);
  });
  LuaSchemaRegistry::SetFunction(
      input, "input", "get_key_display_name",
      [](const std::string& scancodeName) -> std::string { return InputSystem::GetKeyDisplayName(scancodeName); });
  LuaSchemaRegistry::SetFunction(
      input, "input", "get_action_display_name",
      [&system](const std::string& action, const sol::optional<std::string>& device) -> std::string {
        return system.GetActionDisplayName(action, device.value_or(""));
      });

  LuaSchemaRegistry::SetFunction(input, "input", "on_key_down", [&system](sol::protected_function fn) -> uint64_t {
    return system.AddOnKeyDown(std::move(fn));
  });
  LuaSchemaRegistry::SetFunction(input, "input", "on_key_up", [&system](sol::protected_function fn) -> uint64_t {
    return system.AddOnKeyUp(std::move(fn));
  });
  LuaSchemaRegistry::SetFunction(input, "input", "on_mouse_down", [&system](sol::protected_function fn) -> uint64_t {
    return system.AddOnMouseDown(std::move(fn));
  });
  LuaSchemaRegistry::SetFunction(input, "input", "on_mouse_up", [&system](sol::protected_function fn) -> uint64_t {
    return system.AddOnMouseUp(std::move(fn));
  });
  LuaSchemaRegistry::SetFunction(input, "input", "on_mouse_wheel", [&system](sol::protected_function fn) -> uint64_t {
    return system.AddOnMouseWheel(std::move(fn));
  });
  LuaSchemaRegistry::SetFunction(input, "input", "on_gamepad_down", [&system](sol::protected_function fn) -> uint64_t {
    return system.AddOnGamepadDown(std::move(fn));
  });
  LuaSchemaRegistry::SetFunction(input, "input", "on_gamepad_up", [&system](sol::protected_function fn) -> uint64_t {
    return system.AddOnGamepadUp(std::move(fn));
  });
  LuaSchemaRegistry::SetFunction(
      input, "input", "on_gamepad_disconnected",
      [&system](sol::protected_function fn) -> uint64_t { return system.AddOnGamepadDisconnected(std::move(fn)); });

  LuaSchemaRegistry::SetFunction(input, "input", "off_key_down",
                                 [&system](const uint64_t id) -> bool { return system.RemoveOnKeyDown(id); });
  LuaSchemaRegistry::SetFunction(input, "input", "off_key_up",
                                 [&system](const uint64_t id) -> bool { return system.RemoveOnKeyUp(id); });
  LuaSchemaRegistry::SetFunction(input, "input", "off_mouse_down",
                                 [&system](const uint64_t id) -> bool { return system.RemoveOnMouseDown(id); });
  LuaSchemaRegistry::SetFunction(input, "input", "off_mouse_up",
                                 [&system](const uint64_t id) -> bool { return system.RemoveOnMouseUp(id); });
  LuaSchemaRegistry::SetFunction(input, "input", "off_mouse_wheel",
                                 [&system](const uint64_t id) -> bool { return system.RemoveOnMouseWheel(id); });
  LuaSchemaRegistry::SetFunction(input, "input", "off_gamepad_down",
                                 [&system](const uint64_t id) -> bool { return system.RemoveOnGamepadDown(id); });
  LuaSchemaRegistry::SetFunction(input, "input", "off_gamepad_up",
                                 [&system](const uint64_t id) -> bool { return system.RemoveOnGamepadUp(id); });
  LuaSchemaRegistry::SetFunction(input, "input", "off_gamepad_disconnected", [&system](const uint64_t id) -> bool {
    return system.RemoveOnGamepadDisconnected(id);
  });
  LuaSchemaRegistry::SetFunction(input, "input", "unsubscribe",
                                 [&system](const uint64_t id) -> bool { return system.Unsubscribe(id); });

  LuaSchemaRegistry::SetFunction(input, "input", "begin_rebind_capture",
                                 [&system](sol::protected_function fn) { system.BeginRebindCapture(std::move(fn)); });
  LuaSchemaRegistry::SetFunction(input, "input", "cancel_rebind_capture",
                                 [&system]() { system.CancelRebindCapture(); });
  LuaSchemaRegistry::SetFunction(input, "input", "is_rebind_capture_active",
                                 [&system]() -> bool { return system.IsRebindCaptureActive(); });
}
}  // namespace

void LuaSystemBinding<InputSystem>::bind(sol::state& lua, InputSystem& system) {
  lua["input"] = lua.create_table();
  sol::table input = lua["input"];

  LuaSchemaRegistry::SetFunction(input, "input", "is_key_down",
                                 [&system](const std::string& name) { return system.IsKeyDown(name); });
  LuaSchemaRegistry::SetFunction(input, "input", "is_key_pressed",
                                 [&system](const std::string& name) { return system.IsKeyPressed(name); });
  LuaSchemaRegistry::SetFunction(input, "input", "is_key_released",
                                 [&system](const std::string& name) { return system.IsKeyReleased(name); });
  LuaSchemaRegistry::SetFunction(input, "input", "is_mouse_down",
                                 [&system](const sol::object& btn) { return system.IsMouseDown(ToMouseButton(btn)); });
  LuaSchemaRegistry::SetFunction(input, "input", "is_mouse_pressed", [&system](const sol::object& btn) {
    return system.IsMousePressed(ToMouseButton(btn));
  });
  LuaSchemaRegistry::SetFunction(input, "input", "is_mouse_released", [&system](const sol::object& btn) {
    return system.IsMouseReleased(ToMouseButton(btn));
  });
  LuaSchemaRegistry::SetFunction(input, "input", "is_hovered", [&system]() -> bool {
    return system.GetRegistry() ? system.GetRegistry()->Get<ViewportInfo>().isHovered : true;
  });
  LuaSchemaRegistry::SetFunction(input, "input", "is_focused", [&system]() -> bool {
    return system.GetRegistry() ? system.GetRegistry()->Get<ViewportInfo>().isFocused : true;
  });
  LuaSchemaRegistry::SetFunction(input, "input", "mouse_position",
                                 [&system]() { return glm::vec2(system.MouseX(), system.MouseY()); });
  LuaSchemaRegistry::SetFunction(input, "input", "mouse_position_xy", [&system]() -> std::tuple<float, float> {
    return {system.MouseX(), system.MouseY()};
  });
  LuaSchemaRegistry::SetFunction(input, "input", "mouse_wheel",
                                 [&system]() { return glm::vec2(system.WheelDx(), system.WheelDy()); });
  LuaSchemaRegistry::SetFunction(input, "input", "mouse_wheel_xy", [&system]() -> std::tuple<float, float> {
    return {system.WheelDx(), system.WheelDy()};
  });

  BindActionAndGamepadApi(input, system);
  BindGamepadAndCallbackApi(input, system);
}
