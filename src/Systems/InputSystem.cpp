#include "Systems/InputSystem.h"

#include <SDL3/SDL.h>
#include <SDL3_image/SDL_image.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <glm/glm.hpp>
#include <string>
#include <string_view>

#include "AssetManager/AssetManager.h"
#include "Components/ViewportInfo.h"
#include "Game/GameConfig.h"
#include "General/FileSandbox.h"
#include "Systems/InputRecorder.h"

void InputSystem::BeginFrame() {
  const auto* recorder = registry_ ? registry_->TryGet<InputRecorder>() : nullptr;
  if (recorder != nullptr && recorder->IsPlayingBack()) {
    return;
  }

  float mx = 0.0f;
  float my = 0.0f;
  SDL_GetMouseState(&mx, &my);

  if (registry_) {
    const auto& viewport = registry_->Get<ViewportInfo>();
    const auto& config = registry_->Get<GameConfig>();
    const glm::vec2 transformed = viewport.TransformCoordinates(mx, my, config.windowWidth, config.windowHeight);
    mouseX_ = transformed.x;
    mouseY_ = transformed.y;
  } else {
    mouseX_ = mx;
    mouseY_ = my;
  }

  if (!connectedGamepads_.empty() || SDL_HasGamepad()) {
    PollGamepadAxes();
  }
}

#ifndef OCTARINE_SHIPPED
void InputSystem::WarnUnknownToken(const std::string_view kind, const std::string_view token) const {
  if (token.empty()) return;
  const std::string key = std::string(kind) + ":" + std::string(token);
  if (warnedUnknownTokens_.insert(key).second) {
    Logger::Warn("InputSystem: unrecognized gamepad " + std::string(kind) + " '" + std::string(token) + "'");
  }
}
#endif

#ifndef OCTARINE_SHIPPED
bool InputSystem::ShouldLogInput() const {
  if (!registry_) return false;
  const auto* config = registry_->TryGet<GameConfig>();
  return config && config->GetEngineOptions().logInputEvents;
}
#endif

void InputSystem::ApplyKeyScancodeTransition(const size_t idx, const std::string& key, const bool isPressed) {
  if (isPressed) {
    if (!heldScancodes_.test(idx)) {
      pressedScancodes_.set(idx);
      simPressedScancodes_.set(idx);
      Dispatch(onKeyDown_, key);
    }
    heldScancodes_.set(idx);
    return;
  }
  if (heldScancodes_.test(idx)) {
    heldScancodes_.reset(idx);
    pressedScancodes_.reset(idx);
    releasedScancodes_.set(idx);
    simReleasedScancodes_.set(idx);
    Dispatch(onKeyUp_, key);
  }
}

void InputSystem::OnKeyInput(const KeyInputEvent& event) {
  if (event.isPressed && !IsViewportFocused()) {
    return;
  }

  const SDL_Scancode sc = ResolveEventScancode(event);
  if (sc == SDL_SCANCODE_UNKNOWN || sc >= SDL_SCANCODE_COUNT) {
    return;
  }

  const std::string key = ScancodeToCanonicalName(sc);
  if (rebindCaptureActive_) {
    if (event.isPressed && !key.empty()) {
      DeliverRebindCapture("keyboard", key, GetKeyDisplayName(key));
    } else if (!event.isPressed) {
      heldScancodes_.reset(static_cast<size_t>(sc));
      pressedScancodes_.reset(static_cast<size_t>(sc));
    }
    return;
  }

#ifndef OCTARINE_SHIPPED
  if (ShouldLogInput()) {
    Logger::Info("[input] key " + std::string(event.isPressed ? "down" : "up") + ": " + key);
  }
#endif
  ApplyKeyScancodeTransition(static_cast<size_t>(sc), key, event.isPressed);
}

void InputSystem::OnMouseInput(const MouseInputEvent& event) {
  if (registry_ && (event.event.type == SDL_EVENT_MOUSE_BUTTON_DOWN)) {
    const auto* viewport = registry_->TryGet<ViewportInfo>();
    if (viewport && !viewport->isHovered) {
      return;
    }
  }

  const int btn = static_cast<int>(event.event.button);
  float x = event.event.x;
  float y = event.event.y;

  if (registry_) {
    const auto& viewport = registry_->Get<ViewportInfo>();
    const auto& config = registry_->Get<GameConfig>();
    const glm::vec2 transformed = viewport.TransformCoordinates(x, y, config.windowWidth, config.windowHeight);
    x = transformed.x;
    y = transformed.y;
  }

  if (event.event.type == SDL_EVENT_MOUSE_MOTION) {
    mouseX_ = x;
    mouseY_ = y;
    return;
  }

#ifndef OCTARINE_SHIPPED
  if (ShouldLogInput()) {
    const bool down = event.event.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
    Logger::Info("[input] mouse " + std::string(down ? "down" : "up") + " btn " + std::to_string(btn) + " at (" +
                 std::to_string(x) + ", " + std::to_string(y) + ")");
  }
#endif

  if (event.event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
    if (heldMouseButtons_.find(btn) == heldMouseButtons_.end()) {
      pressedMouseButtons_.insert(btn);
      simPressedMouseButtons_.insert(btn);
      Dispatch(onMouseDown_, btn, x, y);
    }
    heldMouseButtons_.insert(btn);
  } else if (event.event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
    heldMouseButtons_.erase(btn);
    pressedMouseButtons_.erase(btn);
    releasedMouseButtons_.insert(btn);
    simReleasedMouseButtons_.insert(btn);
    Dispatch(onMouseUp_, btn, x, y);
  }
}

void InputSystem::OnMouseWheel(const MouseWheelEvent& event) {
  if (registry_) {
    const auto& viewport = registry_->Get<ViewportInfo>();
    if (!viewport.isHovered) {
      return;
    }
  }

#ifndef OCTARINE_SHIPPED
  if (ShouldLogInput()) {
    Logger::Info("[input] wheel " + std::to_string(event.dx) + ", " + std::to_string(event.dy));
  }
#endif

  wheelDx_ += event.dx;
  wheelDy_ += event.dy;
  simWheelDx_ += event.dx;
  simWheelDy_ += event.dy;
  Dispatch(onMouseWheel_, event.dx, event.dy);
}

void InputSystem::InitGamepadAliases() {
  gamepadAliases_["a"] = {"south", "a", "cross"};
  gamepadAliases_["b"] = {"east", "b", "circle"};
  gamepadAliases_["x"] = {"west", "x", "square"};
  gamepadAliases_["y"] = {"north", "y", "triangle"};
  gamepadAliases_["south"] = {"south", "a", "cross"};
  gamepadAliases_["east"] = {"east", "b", "circle"};
  gamepadAliases_["west"] = {"west", "x", "square"};
  gamepadAliases_["north"] = {"north", "y", "triangle"};
  gamepadAliases_["cross"] = {"south", "a", "cross"};
  gamepadAliases_["circle"] = {"east", "b", "circle"};
  gamepadAliases_["square"] = {"west", "x", "square"};
  gamepadAliases_["triangle"] = {"north", "y", "triangle"};

  gamepadAliases_["lb"] = {"leftshoulder", "lb", "l1", "left shoulder"};
  gamepadAliases_["rb"] = {"rightshoulder", "rb", "r1", "right shoulder"};
  gamepadAliases_["leftshoulder"] = {"leftshoulder", "lb", "l1", "left shoulder"};
  gamepadAliases_["rightshoulder"] = {"rightshoulder", "rb", "r1", "right shoulder"};
  gamepadAliases_["left shoulder"] = {"leftshoulder", "lb", "l1", "left shoulder"};
  gamepadAliases_["right shoulder"] = {"rightshoulder", "rb", "r1", "right shoulder"};
  gamepadAliases_["l1"] = {"leftshoulder", "lb", "l1", "left shoulder"};
  gamepadAliases_["r1"] = {"rightshoulder", "rb", "r1", "right shoulder"};

  gamepadAliases_["ls"] = {"leftstick", "ls", "l3", "left stick"};
  gamepadAliases_["rs"] = {"rightstick", "rs", "r3", "right stick"};
  gamepadAliases_["leftstick"] = {"leftstick", "ls", "l3", "left stick"};
  gamepadAliases_["rightstick"] = {"rightstick", "rs", "r3", "right stick"};
  gamepadAliases_["left stick"] = {"leftstick", "ls", "l3", "left stick"};
  gamepadAliases_["right stick"] = {"rightstick", "rs", "r3", "right stick"};
  gamepadAliases_["l3"] = {"leftstick", "ls", "l3", "left stick"};
  gamepadAliases_["r3"] = {"rightstick", "rs", "r3", "right stick"};

  gamepadAliases_["start"] = {"start", "menu", "options"};
  gamepadAliases_["menu"] = {"start", "menu", "options"};
  gamepadAliases_["options"] = {"start", "menu", "options"};

  gamepadAliases_["back"] = {"back", "select", "share", "view"};
  gamepadAliases_["select"] = {"back", "select", "share", "view"};
  gamepadAliases_["share"] = {"back", "select", "share", "view"};
  gamepadAliases_["view"] = {"back", "select", "share", "view"};

  gamepadAliases_["guide"] = {"guide", "home"};
  gamepadAliases_["home"] = {"guide", "home"};

  gamepadAliases_["dpad_up"] = {"dpup", "dpad_up", "up", "dpad up"};
  gamepadAliases_["dpup"] = {"dpup", "dpad_up", "up", "dpad up"};
  gamepadAliases_["up"] = {"dpup", "dpad_up", "up", "dpad up"};
  gamepadAliases_["dpad up"] = {"dpup", "dpad_up", "up", "dpad up"};

  gamepadAliases_["dpad_down"] = {"dpdown", "dpad_down", "down", "dpad down"};
  gamepadAliases_["dpdown"] = {"dpdown", "dpad_down", "down", "dpad down"};
  gamepadAliases_["down"] = {"dpdown", "dpad_down", "down", "dpad down"};
  gamepadAliases_["dpad down"] = {"dpdown", "dpad_down", "down", "dpad down"};

  gamepadAliases_["dpad_left"] = {"dpleft", "dpad_left", "left", "dpad left"};
  gamepadAliases_["dpleft"] = {"dpleft", "dpad_left", "left", "dpad left"};
  gamepadAliases_["left"] = {"dpleft", "dpad_left", "left", "dpad left"};
  gamepadAliases_["dpad left"] = {"dpleft", "dpad_left", "left", "dpad left"};

  gamepadAliases_["dpad_right"] = {"dpright", "dpad_right", "right", "dpad right"};
  gamepadAliases_["dpright"] = {"dpright", "dpad_right", "right", "dpad right"};
  gamepadAliases_["right"] = {"dpright", "dpad_right", "right", "dpad right"};
  gamepadAliases_["dpad right"] = {"dpright", "dpad_right", "right", "dpad right"};

  gamepadAliases_["lt"] = {"lt", "l2", "lefttrigger", "left_trigger", "left trigger"};
  gamepadAliases_["l2"] = {"lt", "l2", "lefttrigger", "left_trigger", "left trigger"};
  gamepadAliases_["lefttrigger"] = {"lt", "l2", "lefttrigger", "left_trigger", "left trigger"};
  gamepadAliases_["left_trigger"] = {"lt", "l2", "lefttrigger", "left_trigger", "left trigger"};
  gamepadAliases_["left trigger"] = {"lt", "l2", "lefttrigger", "left_trigger", "left trigger"};

  gamepadAliases_["rt"] = {"rt", "r2", "righttrigger", "right_trigger", "right trigger"};
  gamepadAliases_["r2"] = {"rt", "r2", "righttrigger", "right_trigger", "right trigger"};
  gamepadAliases_["righttrigger"] = {"rt", "r2", "righttrigger", "right_trigger", "right trigger"};
  gamepadAliases_["right_trigger"] = {"rt", "r2", "righttrigger", "right_trigger", "right trigger"};
  gamepadAliases_["right trigger"] = {"rt", "r2", "righttrigger", "right_trigger", "right trigger"};
}

void InputSystem::ApplyGamepadButtonState(const std::string& btn, const bool isPressed) {
  if (isPressed) {
    if (heldGamepadButtons_.find(btn) == heldGamepadButtons_.end()) {
      pressedGamepadButtons_.insert(btn);
      simPressedGamepadButtons_.insert(btn);
      Dispatch(onGamepadDown_, btn);
    }
    heldGamepadButtons_.insert(btn);
    return;
  }
  if (heldGamepadButtons_.erase(btn) > 0) {
    pressedGamepadButtons_.erase(btn);
    releasedGamepadButtons_.insert(btn);
    simReleasedGamepadButtons_.insert(btn);
    Dispatch(onGamepadUp_, btn);
  }
}

void InputSystem::OnGamepadButton(const GamepadButtonEvent& event) {
  if (event.isPressed && !IsViewportFocused()) return;

  const std::string btn = CanonicalizeGamepadButton(event.buttonName);
  if (btn.empty()) return;

  if (event.isPressed && event.which != 0) {
    NoteGamepadActivity(event.which);
  }

  if (rebindCaptureActive_) {
    if (event.isPressed) {
      DeliverRebindCapture("gamepad", btn, GetButtonLabel(btn));
    } else {
      heldGamepadButtons_.erase(btn);
      pressedGamepadButtons_.erase(btn);
    }
    return;
  }

#ifndef OCTARINE_SHIPPED
  if (ShouldLogInput()) {
    Logger::Info("[input] gamepad " + std::string(event.isPressed ? "down" : "up") + ": " + btn);
  }
#endif

  ApplyGamepadButtonState(btn, event.isPressed);
}

void InputSystem::OnWindowLifecycle(const WindowLifecycleEvent& event) {
  const bool wasEffectiveFocused = IsWindowFocused();
  windowFocused_ = event.focused;
  windowMinimized_ = event.minimized;
  externalOverlayActive_ = event.overlayActive;
  const bool nowEffectiveFocused = IsWindowFocused();
  if (event.reason == WindowLifecycleEvent::Reason::FocusLost ||
      event.reason == WindowLifecycleEvent::Reason::Minimized ||
      event.reason == WindowLifecycleEvent::Reason::OverlayOpened) {
    ClearHeldInputs();
    OnWindowFocusLost();
  } else if (nowEffectiveFocused && !wasEffectiveFocused) {
    OnWindowFocusGained();
  }
  if (nowEffectiveFocused != wasEffectiveFocused) {
    Dispatch(onWindowFocusChanged_, nowEffectiveFocused, std::string(WindowLifecycleReasonToString(event.reason)));
  }
}

bool InputSystem::IsKeyDown(const std::string& key) const {
  if (registry_) {
    const auto* viewport = registry_->TryGet<ViewportInfo>();
    if (viewport && !viewport->isFocused) return false;
  }
  return MatchesScancodeSet(key, heldScancodes_);
}

bool InputSystem::IsKeyPressed(const std::string& key) const {
  if (registry_) {
    const auto* viewport = registry_->TryGet<ViewportInfo>();
    if (viewport && !viewport->isFocused) return false;
  }
  return MatchesScancodeSet(key, simEdgePhase_ ? simPressedScancodes_ : pressedScancodes_);
}

bool InputSystem::IsKeyReleased(const std::string& key) const {
  if (registry_) {
    const auto* viewport = registry_->TryGet<ViewportInfo>();
    if (viewport && !viewport->isFocused) return false;
  }
  return MatchesScancodeSet(key, simEdgePhase_ ? simReleasedScancodes_ : releasedScancodes_);
}

bool InputSystem::IsGamepadButtonDown(const std::string& button) const {
  if (registry_) {
    const auto* viewport = registry_->TryGet<ViewportInfo>();
    if (viewport && !viewport->isFocused) return false;
  }
  return MatchesGamepadSet(button, heldGamepadButtons_);
}

bool InputSystem::IsGamepadButtonPressed(const std::string& button) const {
  if (registry_) {
    const auto* viewport = registry_->TryGet<ViewportInfo>();
    if (viewport && !viewport->isFocused) return false;
  }
  return MatchesGamepadSet(button, simEdgePhase_ ? simPressedGamepadButtons_ : pressedGamepadButtons_);
}

bool InputSystem::IsGamepadButtonReleased(const std::string& button) const {
  if (registry_) {
    const auto* viewport = registry_->TryGet<ViewportInfo>();
    if (viewport && !viewport->isFocused) return false;
  }
  return MatchesGamepadSet(button, simEdgePhase_ ? simReleasedGamepadButtons_ : releasedGamepadButtons_);
}

bool InputSystem::IsGamepadConnected() const {
  return !connectedGamepads_.empty() || activeGamepadId_ != 0 || SDL_HasGamepad();
}

void InputSystem::SyncConnectedGamepads() {
  int count = 0;
  SDL_JoystickID* gamepads = SDL_GetGamepads(&count);
  if (!gamepads) return;
  for (int i = 0; i < count; ++i) {
    OnGamepadAdded(gamepads[i]);
  }
  SDL_free(gamepads);
}

void InputSystem::OnGamepadAdded(const SDL_JoystickID id, SDL_Gamepad* pad) {
  if (id == 0) return;
  if (!pad) {
    pad = SDL_GetGamepadFromID(id);
    if (!pad) pad = SDL_OpenGamepad(id);
  }
  if (!pad) return;
  for (auto& entry : connectedGamepads_) {
    if (entry.id == id) {
      entry.handle = pad;
      return;
    }
  }
  connectedGamepads_.push_back({id, pad});
  if (activeGamepadId_ == 0) {
    activeGamepadId_ = id;
  }
}

void InputSystem::RegisterVirtualGamepad(const SDL_JoystickID id) {
  if (id == 0) return;
  for (const auto& entry : connectedGamepads_) {
    if (entry.id == id) return;
  }
  connectedGamepads_.push_back({id, nullptr});
  if (activeGamepadId_ == 0) {
    activeGamepadId_ = id;
  }
}

void InputSystem::OnGamepadRemoved(const SDL_JoystickID id) {
  if (id == 0) return;
  const bool wasActive = (activeGamepadId_ != 0 && activeGamepadId_ == id);
  std::erase_if(connectedGamepads_, [id](const ConnectedGamepad& entry) { return entry.id == id; });
  if (wasActive) {
    heldGamepadButtons_.clear();
    pressedGamepadButtons_.clear();
    releasedGamepadButtons_.clear();
    simPressedGamepadButtons_.clear();
    simReleasedGamepadButtons_.clear();
    gamepadAxes_.fill(0.0f);
    triggerDigitalDown_.fill(false);
    activeGamepadId_ = connectedGamepads_.empty() ? 0 : connectedGamepads_.front().id;
    Dispatch(onGamepadDisconnected_, static_cast<uint32_t>(id), !connectedGamepads_.empty());
  } else if (connectedGamepads_.empty()) {
    heldGamepadButtons_.clear();
    gamepadAxes_.fill(0.0f);
    triggerDigitalDown_.fill(false);
  }
}

void InputSystem::NoteGamepadActivity(const SDL_JoystickID id) {
  if (id == 0) return;
  for (const auto& entry : connectedGamepads_) {
    if (entry.id == id) {
      activeGamepadId_ = id;
      return;
    }
  }
}

SDL_Gamepad* InputSystem::FindActiveGamepad() const noexcept {
  for (const auto& entry : connectedGamepads_) {
    if (entry.id == activeGamepadId_ && entry.handle != nullptr) {
      return entry.handle;
    }
  }
  for (const auto& entry : connectedGamepads_) {
    if (entry.handle != nullptr) return entry.handle;
  }
  return nullptr;
}

bool InputSystem::IsViewportFocused() const {
  if (!registry_) return true;
  const auto* viewport = registry_->TryGet<ViewportInfo>();
  return !viewport || viewport->isFocused;
}

void InputSystem::UpdateTriggerDigitalState(const SDL_GamepadAxis axis, const float normalizedValue) {
  if (axis != SDL_GAMEPAD_AXIS_LEFT_TRIGGER && axis != SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) {
    return;
  }
  const size_t idx = (axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER) ? 0u : 1u;
  const char* trigName = (idx == 0u) ? "lt" : "rt";
  const bool wasDown = triggerDigitalDown_[idx];
  constexpr float kTriggerPressThreshold = 0.45f;
  constexpr float kTriggerReleaseThreshold = 0.35f;
  const bool nowDown =
      wasDown ? (normalizedValue >= kTriggerReleaseThreshold) : (normalizedValue >= kTriggerPressThreshold);
  if (nowDown == wasDown || (nowDown && !IsViewportFocused())) {
    return;
  }
  triggerDigitalDown_[idx] = nowDown;
  const GamepadButtonEvent trigEvent(activeGamepadId_, SDL_GAMEPAD_BUTTON_INVALID, trigName, nowDown);
  if (eventBus_ != nullptr) {
    eventBus_->EmitEvent<GamepadButtonEvent>(trigEvent);
  } else {
    OnGamepadButton(trigEvent);
  }
}

void InputSystem::HandleGamepadAxisRebindCapture(const SDL_GamepadAxis axis, const bool isTrigger,
                                                 const float clamped) {
  const auto axisIdx = static_cast<size_t>(axis);
  if (isTrigger) {
    if (clamped < 0.35f) {
      rebindInitialAxisHigh_[axisIdx] = false;
      return;
    }
    if (clamped >= 0.45f && !rebindInitialAxisHigh_[axisIdx]) {
      const std::string code = (axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER) ? "lt" : "rt";
      DeliverRebindCapture("gamepad", code, GetButtonLabel(code));
      gamepadAxes_[axisIdx] = 0.0f;
    }
    return;
  }
  if (std::abs(clamped) < 0.35f) {
    rebindInitialAxisHigh_[axisIdx] = false;
    return;
  }
  if (std::abs(clamped) < 0.75f || rebindInitialAxisHigh_[axisIdx]) {
    return;
  }
  struct StickAxisDesc {
    SDL_GamepadAxis axis;
    const char* code;
    const char* label;
  };
  static constexpr std::array<StickAxisDesc, 4> kStickAxes = {{
      {SDL_GAMEPAD_AXIS_LEFTX, "leftx", "Left Stick X"},
      {SDL_GAMEPAD_AXIS_LEFTY, "lefty", "Left Stick Y"},
      {SDL_GAMEPAD_AXIS_RIGHTX, "rightx", "Right Stick X"},
      {SDL_GAMEPAD_AXIS_RIGHTY, "righty", "Right Stick Y"},
  }};
  for (const auto& entry : kStickAxes) {
    if (entry.axis == axis) {
      DeliverRebindCapture("gamepad", entry.code, entry.label);
      gamepadAxes_[axisIdx] = 0.0f;
      return;
    }
  }
}

void InputSystem::SetGamepadAxis(const SDL_GamepadAxis axis, const float normalizedValue) {
  if (axis < 0 || axis >= SDL_GAMEPAD_AXIS_COUNT) return;
  const bool isTrigger = (axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
  const float clamped = std::clamp(normalizedValue, isTrigger ? 0.0f : -1.0f, 1.0f);
  if (rebindCaptureActive_) {
    HandleGamepadAxisRebindCapture(axis, isTrigger, clamped);
    return;
  }
  gamepadAxes_[static_cast<size_t>(axis)] = clamped;
  UpdateTriggerDigitalState(axis, clamped);
}

void InputSystem::PollGamepadAxes() {
  if (connectedGamepads_.empty() && SDL_HasGamepad()) {
    SyncConnectedGamepads();
  }
  SDL_Gamepad* pad = FindActiveGamepad();
  if (!pad) return;

  static constexpr std::array<SDL_GamepadAxis, 6> kAxes = {
      SDL_GAMEPAD_AXIS_LEFTX,  SDL_GAMEPAD_AXIS_LEFTY,        SDL_GAMEPAD_AXIS_RIGHTX,
      SDL_GAMEPAD_AXIS_RIGHTY, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER,
  };
  for (const SDL_GamepadAxis axis : kAxes) {
    const Sint16 raw = SDL_GetGamepadAxis(pad, axis);
    const float norm = (raw < 0) ? (static_cast<float>(raw) / 32768.0f) : (static_cast<float>(raw) / 32767.0f);
    SetGamepadAxis(axis, norm);
  }
}

namespace {
struct CanonicalEntry {
  std::string_view alias;
  std::string_view canonical;
};

constexpr std::array<CanonicalEntry, 62> kCanonicalGamepadButtons = {{
    {"south", "south"},
    {"a", "south"},
    {"cross", "south"},
    {"east", "east"},
    {"b", "east"},
    {"circle", "east"},
    {"west", "west"},
    {"x", "west"},
    {"square", "west"},
    {"north", "north"},
    {"y", "north"},
    {"triangle", "north"},
    {"lb", "lb"},
    {"leftshoulder", "lb"},
    {"l1", "lb"},
    {"left shoulder", "lb"},
    {"left_shoulder", "lb"},
    {"rb", "rb"},
    {"rightshoulder", "rb"},
    {"r1", "rb"},
    {"right shoulder", "rb"},
    {"right_shoulder", "rb"},
    {"lt", "lt"},
    {"l2", "lt"},
    {"lefttrigger", "lt"},
    {"left_trigger", "lt"},
    {"left trigger", "lt"},
    {"rt", "rt"},
    {"r2", "rt"},
    {"righttrigger", "rt"},
    {"right_trigger", "rt"},
    {"right trigger", "rt"},
    {"ls", "ls"},
    {"leftstick", "ls"},
    {"l3", "ls"},
    {"left stick", "ls"},
    {"left_stick", "ls"},
    {"rs", "rs"},
    {"rightstick", "rs"},
    {"r3", "rs"},
    {"right stick", "rs"},
    {"right_stick", "rs"},
    {"dpad_up", "dpad_up"},
    {"dpup", "dpad_up"},
    {"up", "dpad_up"},
    {"dpad up", "dpad_up"},
    {"dpad_down", "dpad_down"},
    {"dpdown", "dpad_down"},
    {"down", "dpad_down"},
    {"dpad down", "dpad_down"},
    {"dpad_left", "dpad_left"},
    {"dpleft", "dpad_left"},
    {"left", "dpad_left"},
    {"dpad left", "dpad_left"},
    {"dpad_right", "dpad_right"},
    {"dpright", "dpad_right"},
    {"right", "dpad_right"},
    {"dpad right", "dpad_right"},
    {"start", "start"},
    {"menu", "start"},
    {"options", "start"},
    {"back", "back"},
}};

constexpr std::array<CanonicalEntry, 13> kCanonicalExtraGamepadButtons = {{
    {"select", "back"},
    {"share", "back"},
    {"view", "back"},
    {"guide", "guide"},
    {"home", "guide"},
    {"misc1", "misc1"},
    {"touchpad", "touchpad"},
    {"paddle1", "paddle1"},
    {"paddle2", "paddle2"},
    {"paddle3", "paddle3"},
    {"paddle4", "paddle4"},
    {"left_stick_click", "ls"},
    {"right_stick_click", "rs"},
}};

std::string_view TrimAsciiSv(std::string_view s) noexcept {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1);
  }
  return s;
}

bool IsAmbiguousKeyboardKeyName(const std::string_view lower) {
  return lower == "a" || lower == "b" || lower == "x" || lower == "y" || lower == "home" || lower == "menu" ||
         lower == "select";
}

bool IsSharedDirectionToken(const std::string_view lower) {
  return lower == "up" || lower == "down" || lower == "left" || lower == "right";
}

bool IsExtraGamepadOnlyToken(const std::string_view lower) {
  return lower == "misc1" || lower == "touchpad" || lower == "paddle1" || lower == "paddle2" || lower == "paddle3" ||
         lower == "paddle4";
}

bool StripPrefix(std::string_view& token, const std::string_view prefix) {
  if (!token.starts_with(prefix)) return false;
  token.remove_prefix(prefix.size());
  return true;
}

std::string_view StripAnyDevicePrefix(std::string_view token) {
  token = TrimAsciiSv(token);
  if (StripPrefix(token, "gamepad:") || StripPrefix(token, "pad:") || StripPrefix(token, "gp:")) {
    return TrimAsciiSv(token);
  }
  (void)(StripPrefix(token, "key:") || StripPrefix(token, "kb:"));
  return TrimAsciiSv(token);
}

SDL_GamepadAxis ResolveAxisAlias(const std::string_view lower) {
  if (lower == "leftx" || lower == "left_x" || lower == "lx") return SDL_GAMEPAD_AXIS_LEFTX;
  if (lower == "lefty" || lower == "left_y" || lower == "ly") return SDL_GAMEPAD_AXIS_LEFTY;
  if (lower == "rightx" || lower == "right_x" || lower == "rx") return SDL_GAMEPAD_AXIS_RIGHTX;
  if (lower == "righty" || lower == "right_y" || lower == "ry") return SDL_GAMEPAD_AXIS_RIGHTY;
  if (lower == "lt" || lower == "l2" || lower == "lefttrigger" || lower == "left_trigger") {
    return SDL_GAMEPAD_AXIS_LEFT_TRIGGER;
  }
  if (lower == "rt" || lower == "r2" || lower == "righttrigger" || lower == "right_trigger") {
    return SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
  }
  return SDL_GAMEPAD_AXIS_INVALID;
}

constexpr bool IsValidScancode(const SDL_Scancode sc) noexcept {
  return sc != SDL_SCANCODE_UNKNOWN && sc >= 0 && sc < SDL_SCANCODE_COUNT;
}

struct ScancodeAliasEntry {
  std::string_view alias;
  SDL_Scancode scancode;
};

constexpr std::array<ScancodeAliasEntry, 27> kScancodeAliases = {{
    {"esc", SDL_SCANCODE_ESCAPE},
    {"escape", SDL_SCANCODE_ESCAPE},
    {"enter", SDL_SCANCODE_RETURN},
    {"return", SDL_SCANCODE_RETURN},
    {"keypad enter", SDL_SCANCODE_KP_ENTER},
    {"kp enter", SDL_SCANCODE_KP_ENTER},
    {"kp_enter", SDL_SCANCODE_KP_ENTER},
    {"numpad enter", SDL_SCANCODE_KP_ENTER},
    {"space", SDL_SCANCODE_SPACE},
    {"spacebar", SDL_SCANCODE_SPACE},
    {"grave", SDL_SCANCODE_GRAVE},
    {"`", SDL_SCANCODE_GRAVE},
    {"tilde", SDL_SCANCODE_GRAVE},
    {"left ctrl", SDL_SCANCODE_LCTRL},
    {"lctrl", SDL_SCANCODE_LCTRL},
    {"left_ctrl", SDL_SCANCODE_LCTRL},
    {"left control", SDL_SCANCODE_LCTRL},
    {"right ctrl", SDL_SCANCODE_RCTRL},
    {"rctrl", SDL_SCANCODE_RCTRL},
    {"right_ctrl", SDL_SCANCODE_RCTRL},
    {"right control", SDL_SCANCODE_RCTRL},
    {"left shift", SDL_SCANCODE_LSHIFT},
    {"lshift", SDL_SCANCODE_LSHIFT},
    {"left_shift", SDL_SCANCODE_LSHIFT},
    {"right shift", SDL_SCANCODE_RSHIFT},
    {"rshift", SDL_SCANCODE_RSHIFT},
    {"right_shift", SDL_SCANCODE_RSHIFT},
}};

constexpr std::array<ScancodeAliasEntry, 13> kExtraScancodeAliases = {{
    {"left alt", SDL_SCANCODE_LALT},
    {"lalt", SDL_SCANCODE_LALT},
    {"left_alt", SDL_SCANCODE_LALT},
    {"right alt", SDL_SCANCODE_RALT},
    {"ralt", SDL_SCANCODE_RALT},
    {"right_alt", SDL_SCANCODE_RALT},
    {"ctrl", SDL_SCANCODE_LCTRL},
    {"control", SDL_SCANCODE_LCTRL},
    {"shift", SDL_SCANCODE_LSHIFT},
    {"alt", SDL_SCANCODE_LALT},
    {"up", SDL_SCANCODE_UP},
    {"down", SDL_SCANCODE_DOWN},
    {"left", SDL_SCANCODE_LEFT},
}};

struct ScancodePair {
  SDL_Scancode first = SDL_SCANCODE_UNKNOWN;
  SDL_Scancode second = SDL_SCANCODE_UNKNOWN;
};

ScancodePair ResolveScancodeGroup(const std::string_view lower) noexcept {
  if (lower == "ctrl" || lower == "control") return {SDL_SCANCODE_LCTRL, SDL_SCANCODE_RCTRL};
  if (lower == "shift") return {SDL_SCANCODE_LSHIFT, SDL_SCANCODE_RSHIFT};
  if (lower == "alt") return {SDL_SCANCODE_LALT, SDL_SCANCODE_RALT};
  if (lower == "enter" || lower == "return") return {SDL_SCANCODE_RETURN, SDL_SCANCODE_KP_ENTER};
  return {};
}

SDL_GamepadButton CanonicalToSdlGamepadButton(const std::string_view canon) noexcept {
  if (canon == "south") return SDL_GAMEPAD_BUTTON_SOUTH;
  if (canon == "east") return SDL_GAMEPAD_BUTTON_EAST;
  if (canon == "west") return SDL_GAMEPAD_BUTTON_WEST;
  if (canon == "north") return SDL_GAMEPAD_BUTTON_NORTH;
  if (canon == "lb") return SDL_GAMEPAD_BUTTON_LEFT_SHOULDER;
  if (canon == "rb") return SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER;
  if (canon == "ls") return SDL_GAMEPAD_BUTTON_LEFT_STICK;
  if (canon == "rs") return SDL_GAMEPAD_BUTTON_RIGHT_STICK;
  if (canon == "dpad_up") return SDL_GAMEPAD_BUTTON_DPAD_UP;
  if (canon == "dpad_down") return SDL_GAMEPAD_BUTTON_DPAD_DOWN;
  if (canon == "dpad_left") return SDL_GAMEPAD_BUTTON_DPAD_LEFT;
  if (canon == "dpad_right") return SDL_GAMEPAD_BUTTON_DPAD_RIGHT;
  if (canon == "start") return SDL_GAMEPAD_BUTTON_START;
  if (canon == "back") return SDL_GAMEPAD_BUTTON_BACK;
  if (canon == "guide") return SDL_GAMEPAD_BUTTON_GUIDE;
  return SDL_GAMEPAD_BUTTON_INVALID;
}

std::string SdlButtonLabelToString(const SDL_GamepadButtonLabel label) {
  switch (label) {
    case SDL_GAMEPAD_BUTTON_LABEL_A:
      return "A";
    case SDL_GAMEPAD_BUTTON_LABEL_B:
      return "B";
    case SDL_GAMEPAD_BUTTON_LABEL_X:
      return "X";
    case SDL_GAMEPAD_BUTTON_LABEL_Y:
      return "Y";
    case SDL_GAMEPAD_BUTTON_LABEL_CROSS:
      return "Cross";
    case SDL_GAMEPAD_BUTTON_LABEL_CIRCLE:
      return "Circle";
    case SDL_GAMEPAD_BUTTON_LABEL_SQUARE:
      return "Square";
    case SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE:
      return "Triangle";
    default:
      return {};
  }
}

std::string FallbackGamepadButtonLabel(const std::string_view canon, const std::string_view padType) {
  struct ButtonLabelEntry {
    std::string_view canon;
    std::string_view xbox;
    std::string_view playstation;
    std::string_view nintendo;
  };
  static constexpr std::array<ButtonLabelEntry, 17> kLabels = {{
      {"south", "A", "Cross", "B"},
      {"east", "B", "Circle", "A"},
      {"west", "X", "Square", "Y"},
      {"north", "Y", "Triangle", "X"},
      {"lb", "LB", "L1", "L"},
      {"rb", "RB", "R1", "R"},
      {"lt", "LT", "L2", "ZL"},
      {"rt", "RT", "R2", "ZR"},
      {"ls", "LS", "L3", "LS"},
      {"rs", "RS", "R3", "RS"},
      {"start", "Start", "Options", "+"},
      {"back", "Back", "Share", "-"},
      {"dpad_up", "D-Pad Up", "D-Pad Up", "D-Pad Up"},
      {"dpad_down", "D-Pad Down", "D-Pad Down", "D-Pad Down"},
      {"dpad_left", "D-Pad Left", "D-Pad Left", "D-Pad Left"},
      {"dpad_right", "D-Pad Right", "D-Pad Right", "D-Pad Right"},
      {"guide", "Guide", "Guide", "Guide"},
  }};
  for (const auto& entry : kLabels) {
    if (entry.canon != canon) continue;
    if (padType == "playstation") return std::string(entry.playstation);
    if (padType == "nintendo") return std::string(entry.nintendo);
    return std::string(entry.xbox);
  }
  return std::string(canon);
}

std::optional<SDL_SystemCursor> ResolveSystemCursorId(const std::string_view lower) noexcept {
  if (lower == "default" || lower == "arrow") return SDL_SYSTEM_CURSOR_DEFAULT;
  if (lower == "pointer" || lower == "hand") return SDL_SYSTEM_CURSOR_POINTER;
  if (lower == "text" || lower == "ibeam") return SDL_SYSTEM_CURSOR_TEXT;
  if (lower == "crosshair") return SDL_SYSTEM_CURSOR_CROSSHAIR;
  if (lower == "wait" || lower == "busy") return SDL_SYSTEM_CURSOR_WAIT;
  return std::nullopt;
}

SDL_IOStream* OpenCursorAssetIO(const std::string& assetOrPath, const AssetManager* assetManager,
                                const std::string& projectPath) {
  if (assetManager != nullptr) {
    if (const auto* entry = assetManager->GetCatalog().Find(assetOrPath); entry != nullptr) {
      if (SDL_IOStream* io = assetManager->OpenAssetIO(entry->fullPath); io != nullptr) {
        return io;
      }
    }
  }
  if (!projectPath.empty()) {
    const std::string resolved = file_sandbox::Resolve(projectPath, assetOrPath);
    if (resolved.empty()) {
      return nullptr;
    }
    if (assetManager != nullptr) {
      if (SDL_IOStream* io = assetManager->OpenAssetIO(resolved); io != nullptr) {
        return io;
      }
    }
    return SDL_IOFromFile(resolved.c_str(), "rb");
  }
  if (assetManager != nullptr) {
    return nullptr;
  }
  return SDL_IOFromFile(assetOrPath.c_str(), "rb");
}
}  // namespace

SDL_Scancode InputSystem::ResolveEventScancode(const KeyInputEvent& event) noexcept {
  if (IsValidScancode(event.scancode)) {
    return event.scancode;
  }
  if (event.inputKey != SDLK_UNKNOWN) {
    const SDL_Scancode derived = SDL_GetScancodeFromKey(event.inputKey, nullptr);
    if (IsValidScancode(derived)) {
      return derived;
    }
  }
  return SDL_SCANCODE_UNKNOWN;
}

SDL_Scancode InputSystem::ResolveScancode(const std::string_view raw) {
  const std::string_view stripped = StripAnyDevicePrefix(raw);
  if (stripped.empty()) return SDL_SCANCODE_UNKNOWN;

  const std::string lower = MakeKey(std::string(stripped));
  if (lower == "right") return SDL_SCANCODE_RIGHT;
  for (const auto& entry : kScancodeAliases) {
    if (entry.alias == lower) return entry.scancode;
  }
  for (const auto& entry : kExtraScancodeAliases) {
    if (entry.alias == lower) return entry.scancode;
  }

  const std::string trimmedStr(stripped);
  if (const SDL_Scancode direct = SDL_GetScancodeFromName(trimmedStr.c_str()); IsValidScancode(direct)) {
    return direct;
  }
  if (const SDL_Keycode kc = SDL_GetKeyFromName(trimmedStr.c_str()); kc != SDLK_UNKNOWN) {
    if (const SDL_Scancode fromKey = SDL_GetScancodeFromKey(kc, nullptr); IsValidScancode(fromKey)) {
      return fromKey;
    }
  }
  return SDL_SCANCODE_UNKNOWN;
}

std::string InputSystem::ScancodeToCanonicalName(const SDL_Scancode scancode) {
  if (!IsValidScancode(scancode)) return {};
  const char* name = SDL_GetScancodeName(scancode);
  if (name == nullptr || *name == '\0') return {};
  return MakeKey(name);
}

std::string InputSystem::GetKeyDisplayName(const std::string_view scancodeName) {
  const SDL_Scancode sc = ResolveScancode(scancodeName);
  if (!IsValidScancode(sc)) return {};
  const SDL_Keycode kc = SDL_GetKeyFromScancode(sc, SDL_KMOD_NONE, false);
  const char* name = (kc != SDLK_UNKNOWN) ? SDL_GetKeyName(kc) : nullptr;
  if (name == nullptr || *name == '\0') {
    name = SDL_GetScancodeName(sc);
  }
  return (name != nullptr) ? std::string(name) : std::string{};
}

std::string InputSystem::GetActionDisplayName(const std::string& action, const std::string_view preferredDevice) const {
  const bool preferGamepad = (MakeKey(std::string(preferredDevice)) == "gamepad");
  const auto keyBindings = GetActionKeyBindings(action);
  const auto padBindings = GetActionGamepadBindings(action);
  if (preferGamepad) {
    if (!padBindings.empty()) return GetButtonLabel(padBindings.front());
    if (!keyBindings.empty()) return GetKeyDisplayName(keyBindings.front());
    return {};
  }
  if (!keyBindings.empty()) return GetKeyDisplayName(keyBindings.front());
  if (!padBindings.empty()) return GetButtonLabel(padBindings.front());
  return {};
}

bool InputSystem::MatchesScancodeSet(const std::string_view key, const std::bitset<SDL_SCANCODE_COUNT>& set) const {
  if (key.empty()) return false;
  const std::string lower = MakeKey(std::string(StripAnyDevicePrefix(key)));
  if (const auto group = ResolveScancodeGroup(lower); IsValidScancode(group.first)) {
    return set.test(static_cast<size_t>(group.first)) ||
           (IsValidScancode(group.second) && set.test(static_cast<size_t>(group.second)));
  }
  const SDL_Scancode sc = ResolveScancode(lower);
  return IsValidScancode(sc) && set.test(static_cast<size_t>(sc));
}

std::string_view InputSystem::LookupCanonicalGamepadButton(const std::string_view lower) noexcept {
  for (const auto& entry : kCanonicalGamepadButtons) {
    if (entry.alias == lower) return entry.canonical;
  }
  for (const auto& entry : kCanonicalExtraGamepadButtons) {
    if (entry.alias == lower) return entry.canonical;
  }
  return {};
}

std::string InputSystem::CanonicalizeGamepadButton(const std::string_view raw) {
  std::string lower = MakeKey(std::string(StripAnyDevicePrefix(raw)));
  if (const std::string_view canon = LookupCanonicalGamepadButton(lower); !canon.empty()) {
    return std::string(canon);
  }
  return lower;
}

std::string InputSystem::CanonicalizeKeyName(const std::string_view raw) {
  std::string lower = MakeKey(std::string(StripAnyDevicePrefix(raw)));
  if (lower == "ctrl" || lower == "control") return "ctrl";
  if (lower == "shift") return "shift";
  if (lower == "alt") return "alt";
  if (lower == "esc") return "escape";
  if (lower == "enter" || lower == "keypad enter") return "return";
  if (lower == "spacebar") return "space";
  if (const SDL_Scancode sc = ResolveScancode(lower); IsValidScancode(sc)) {
    if (std::string canon = ScancodeToCanonicalName(sc); !canon.empty()) {
      return canon;
    }
  }
  return lower;
}

float InputSystem::GamepadAxis(const std::string& axisName, const float deadzone) const {
  if (!IsViewportFocused()) return 0.0f;
  const SDL_GamepadAxis axis = ResolveAxisAlias(MakeKey(axisName));
  if (axis == SDL_GAMEPAD_AXIS_INVALID || axis >= SDL_GAMEPAD_AXIS_COUNT) {
#ifndef OCTARINE_SHIPPED
    WarnUnknownToken("axis", axisName);
#endif
    return 0.0f;
  }
  const float raw = gamepadAxes_[static_cast<size_t>(axis)];
  const float dz = std::clamp(deadzone, 0.0f, 0.99f);
  const float mag = std::abs(raw);
  if (mag <= dz) return 0.0f;
  const float scaled = std::min(1.0f, (mag - dz) / (1.0f - dz));
  return (raw < 0.0f) ? -scaled : scaled;
}

glm::vec2 InputSystem::GamepadStick(const std::string& stickName, const float deadzone) const {
  if (!IsViewportFocused()) return {0.0f, 0.0f};
  const std::string lower = MakeKey(stickName);
  glm::vec2 raw{0.0f, 0.0f};
  if (lower == "left" || lower == "left_stick" || lower == "leftstick" || lower == "ls") {
    raw = {gamepadAxes_[SDL_GAMEPAD_AXIS_LEFTX], gamepadAxes_[SDL_GAMEPAD_AXIS_LEFTY]};
  } else if (lower == "right" || lower == "right_stick" || lower == "rightstick" || lower == "rs") {
    raw = {gamepadAxes_[SDL_GAMEPAD_AXIS_RIGHTX], gamepadAxes_[SDL_GAMEPAD_AXIS_RIGHTY]};
  } else {
#ifndef OCTARINE_SHIPPED
    WarnUnknownToken("stick", stickName);
#endif
    return {0.0f, 0.0f};
  }
  const float len = glm::length(raw);
  const float dz = std::clamp(deadzone, 0.0f, 0.99f);
  if (len <= dz || len <= 0.0001f) return {0.0f, 0.0f};
  const float scaled = std::min(1.0f, (len - dz) / (1.0f - dz));
  return (raw / len) * scaled;
}

bool InputSystem::MatchesGamepadSet(const std::string& button, const std::unordered_set<std::string>& set) const {
  if (button.empty()) return false;
  const std::string canon = CanonicalizeGamepadButton(button);
  if (set.contains(canon)) return true;
  if (const auto it = gamepadAliases_.find(MakeKey(button)); it != gamepadAliases_.end()) {
    for (const auto& alias : it->second) {
      if (set.contains(alias)) return true;
    }
  }
  return false;
}

bool InputSystem::MatchesGamepadAlias(const std::string& requested, const std::string& actual) const {
  if (requested.empty() || actual.empty()) return false;
  const std::string reqCanon = CanonicalizeGamepadButton(requested);
  const std::string actCanon = CanonicalizeGamepadButton(actual);
  if (reqCanon == actCanon) return true;
  if (const auto it = gamepadAliases_.find(MakeKey(requested)); it != gamepadAliases_.end()) {
    if (it->second.contains(MakeKey(actual)) || it->second.contains(actCanon)) return true;
  }
  return false;
}

bool InputSystem::HasExplicitKeyAlias(const std::string& lhs, const std::string& rhs) const {
  const auto it = keyAliases_.find(lhs);
  return it != keyAliases_.end() && it->second.find(rhs) != it->second.end();
}

bool InputSystem::MatchesKeyAlias(const std::string& requested, const std::string& actual) const {
  if (requested.empty() || actual.empty()) return false;
  const std::string reqLower = MakeKey(std::string(StripAnyDevicePrefix(requested)));
  const std::string actLower = MakeKey(std::string(StripAnyDevicePrefix(actual)));
  if (reqLower == actLower) return true;

  const auto reqGroup = ResolveScancodeGroup(reqLower);
  const auto actGroup = ResolveScancodeGroup(actLower);
  const SDL_Scancode reqSc = IsValidScancode(reqGroup.first) ? reqGroup.first : ResolveScancode(reqLower);
  const SDL_Scancode actSc = IsValidScancode(actGroup.first) ? actGroup.first : ResolveScancode(actLower);
  if (IsValidScancode(reqSc) && IsValidScancode(actSc)) {
    const SDL_Scancode reqSc2 = IsValidScancode(reqGroup.second) ? reqGroup.second : reqSc;
    const SDL_Scancode actSc2 = IsValidScancode(actGroup.second) ? actGroup.second : actSc;
    if (reqSc == actSc || reqSc == actSc2 || reqSc2 == actSc || reqSc2 == actSc2) {
      return true;
    }
  }
  return HasExplicitKeyAlias(reqLower, actLower) || HasExplicitKeyAlias(actLower, reqLower);
}

// Entries in actions_ use "key:" / "gamepad:" prefixes when explicitly bound by device;
// unprefixed legacy entries disambiguate ambiguous names ("a", "b", "x", "y", "up", ...) as keyboard/shared.
std::string_view InputSystem::ResolveKeyToken(std::string_view token) const {
  if (StripPrefix(token, "gamepad:") || StripPrefix(token, "pad:") || StripPrefix(token, "gp:")) return {};
  if (StripPrefix(token, "key:") || StripPrefix(token, "kb:")) return token;
  if (IsAmbiguousKeyboardKeyName(token) || IsSharedDirectionToken(token)) return token;
  if (!LookupCanonicalGamepadButton(token).empty() || IsExtraGamepadOnlyToken(token)) return {};
  return token;
}

std::string_view InputSystem::ResolveGamepadToken(std::string_view token) const {
  if (StripPrefix(token, "key:") || StripPrefix(token, "kb:")) return {};
  if (StripPrefix(token, "gamepad:") || StripPrefix(token, "pad:") || StripPrefix(token, "gp:")) {
    return token;
  }
  if (IsAmbiguousKeyboardKeyName(token)) return {};
  if (IsSharedDirectionToken(token) || !LookupCanonicalGamepadButton(token).empty() || IsExtraGamepadOnlyToken(token)) {
    return token;
  }
  return {};
}

bool InputSystem::IsActionBoundToKey(const std::string& action, const std::string& key) const {
  const auto it = actions_.find(MakeKey(action));
  if (it == actions_.end()) return false;
  return std::ranges::any_of(it->second, [this, &key](const auto& k) {
    const std::string_view keyToken = ResolveKeyToken(k);
    return !keyToken.empty() && MatchesKeyAlias(std::string(keyToken), key);
  });
}

bool InputSystem::IsActionBoundToGamepadButton(const std::string& action, const std::string& button) const {
  const auto it = actions_.find(MakeKey(action));
  if (it == actions_.end()) return false;
  return std::ranges::any_of(it->second, [this, &button](const auto& k) {
    const std::string_view padToken = ResolveGamepadToken(k);
    return !padToken.empty() && MatchesGamepadAlias(std::string(padToken), button);
  });
}

bool InputSystem::IsActionBoundToInput(const std::string& action, const std::string& input) const {
  return IsActionBoundToKey(action, input) || IsActionBoundToGamepadButton(action, input);
}

bool InputSystem::IsMouseDown(const int btn) const {
  if (registry_) {
    const auto* viewport = registry_->TryGet<ViewportInfo>();
    if (viewport && !viewport->isHovered) return false;
  }
  return btn > 0 && heldMouseButtons_.find(btn) != heldMouseButtons_.end();
}

bool InputSystem::IsMousePressed(const int btn) const {
  if (registry_) {
    const auto* viewport = registry_->TryGet<ViewportInfo>();
    if (viewport && !viewport->isHovered) return false;
  }
  const auto& set = simEdgePhase_ ? simPressedMouseButtons_ : pressedMouseButtons_;
  return btn > 0 && set.find(btn) != set.end();
}

bool InputSystem::IsMouseReleased(const int btn) const {
  if (registry_) {
    const auto* viewport = registry_->TryGet<ViewportInfo>();
    if (viewport && !viewport->isHovered) return false;
  }
  const auto& set = simEdgePhase_ ? simReleasedMouseButtons_ : releasedMouseButtons_;
  return btn > 0 && set.find(btn) != set.end();
}

namespace {

void AppendResolvedKeyScancodes(const std::string_view keyToken, std::vector<SDL_Scancode>& out) {
  if (keyToken.empty()) return;
  const std::string lower = InputSystem::MakeKey(std::string(StripAnyDevicePrefix(keyToken)));
  if (const auto group = ResolveScancodeGroup(lower); IsValidScancode(group.first)) {
    out.push_back(group.first);
    if (IsValidScancode(group.second) && group.second != group.first) {
      out.push_back(group.second);
    }
    return;
  }
  if (const SDL_Scancode sc = InputSystem::ResolveScancode(lower); IsValidScancode(sc)) {
    out.push_back(sc);
  }
}

}  // namespace

void InputSystem::RebuildActionCache(const std::string& actionKey) {
  const auto it = actions_.find(actionKey);
  if (it == actions_.end()) {
    actionCache_.erase(actionKey);
    return;
  }
  CachedActionBindings cached{};
  for (const std::string& entry : it->second) {
    AppendResolvedKeyScancodes(ResolveKeyToken(entry), cached.scancodes);
    if (const std::string_view padToken = ResolveGamepadToken(entry); !padToken.empty()) {
      if (std::string canon = CanonicalizeGamepadButton(padToken); !canon.empty()) {
        cached.gamepadButtons.push_back(std::move(canon));
      }
    }
  }
  actionCache_[actionKey] = std::move(cached);
}

bool InputSystem::MatchesCachedAction(const std::string& action, const std::bitset<SDL_SCANCODE_COUNT>& keySet,
                                      const std::unordered_set<std::string>& padSet) const {
  if (!IsViewportFocused()) return false;
  const auto it = actionCache_.find(MakeKey(action));
  if (it == actionCache_.end()) return false;
  const bool keyMatch =
      std::ranges::any_of(it->second.scancodes, [&keySet](const SDL_Scancode sc) { return keySet.test(sc); });
  if (keyMatch) return true;
  return std::ranges::any_of(it->second.gamepadButtons,
                             [&padSet](const std::string& btn) { return padSet.contains(btn); });
}

void InputSystem::Bind(const std::string& action, const std::string& key) {
  const std::string actionKey = MakeKey(action);
  auto& keys = actions_[actionKey];
  const std::string lower = MakeKey(key);
  if (std::ranges::find(keys, lower) == keys.end()) {
    keys.push_back(lower);
  }
  RebuildActionCache(actionKey);
}

void InputSystem::Unbind(const std::string& action, const std::string& key) {
  const std::string actionKey = MakeKey(action);
  const auto it = actions_.find(actionKey);
  if (it == actions_.end()) return;
  const std::string lower = MakeKey(key);
  auto& keys = it->second;
  std::erase(keys, lower);
  if (keys.empty()) actions_.erase(it);
  RebuildActionCache(actionKey);
}

void InputSystem::BindKey(const std::string& action, const std::string& key) {
  const std::string clean = CanonicalizeKeyName(key);
  if (clean.empty()) return;
  const std::string actionKey = MakeKey(action);
  auto& entries = actions_[actionKey];
  const std::string prefixed = "key:" + clean;
  if (std::ranges::find(entries, prefixed) == entries.end()) {
    entries.push_back(prefixed);
  }
  RebuildActionCache(actionKey);
}

void InputSystem::UnbindKey(const std::string& action, const std::string& key) {
  const std::string actionKey = MakeKey(action);
  const auto it = actions_.find(actionKey);
  if (it == actions_.end()) return;
  const std::string clean = CanonicalizeKeyName(key);
  if (clean.empty()) return;

  std::vector<std::string> kept;
  kept.reserve(it->second.size());
  for (const auto& entry : it->second) {
    const std::string_view keyToken = ResolveKeyToken(entry);
    if (!keyToken.empty() && MatchesKeyAlias(std::string(keyToken), clean)) {
      if (const std::string_view padToken = ResolveGamepadToken(entry); !padToken.empty()) {
        kept.push_back("gamepad:" + std::string(padToken));
      }
      continue;
    }
    kept.push_back(entry);
  }
  if (kept.empty()) {
    actions_.erase(it);
  } else {
    it->second = std::move(kept);
  }
  RebuildActionCache(actionKey);
}

void InputSystem::UnbindActionKeys(const std::string& action) {
  const std::string actionKey = MakeKey(action);
  const auto it = actions_.find(actionKey);
  if (it == actions_.end()) return;

  std::vector<std::string> kept;
  kept.reserve(it->second.size());
  for (const auto& entry : it->second) {
    const std::string_view padToken = ResolveGamepadToken(entry);
    if (padToken.empty()) continue;
    kept.push_back(ResolveKeyToken(entry).empty() ? entry : ("gamepad:" + std::string(padToken)));
  }
  if (kept.empty()) {
    actions_.erase(it);
  } else {
    it->second = std::move(kept);
  }
  RebuildActionCache(actionKey);
}

void InputSystem::BindGamepad(const std::string& action, const std::string& button) {
  const std::string stripped = MakeKey(std::string(StripAnyDevicePrefix(button)));
  if (stripped.empty()) return;
  const std::string_view canonView = LookupCanonicalGamepadButton(stripped);
#ifndef OCTARINE_SHIPPED
  if (canonView.empty()) {
    WarnUnknownToken("button", button);
  }
#endif
  const std::string canon = canonView.empty() ? stripped : std::string(canonView);
  const std::string actionKey = MakeKey(action);
  auto& entries = actions_[actionKey];
  const std::string prefixed = "gamepad:" + canon;
  if (std::ranges::find(entries, prefixed) == entries.end()) {
    entries.push_back(prefixed);
  }
  RebuildActionCache(actionKey);
}

void InputSystem::UnbindGamepad(const std::string& action, const std::string& button) {
  const std::string actionKey = MakeKey(action);
  const auto it = actions_.find(actionKey);
  if (it == actions_.end()) return;
  const std::string stripped = MakeKey(std::string(StripAnyDevicePrefix(button)));
  if (stripped.empty()) return;
  const std::string_view canonView = LookupCanonicalGamepadButton(stripped);
#ifndef OCTARINE_SHIPPED
  if (canonView.empty()) {
    WarnUnknownToken("button", button);
  }
#endif
  const std::string canon = canonView.empty() ? stripped : std::string(canonView);

  std::vector<std::string> kept;
  kept.reserve(it->second.size());
  for (const auto& entry : it->second) {
    const std::string_view padToken = ResolveGamepadToken(entry);
    if (!padToken.empty() && MatchesGamepadAlias(std::string(padToken), canon)) {
      if (const std::string_view keyToken = ResolveKeyToken(entry); !keyToken.empty()) {
        kept.push_back("key:" + std::string(keyToken));
      }
      continue;
    }
    kept.push_back(entry);
  }
  if (kept.empty()) {
    actions_.erase(it);
  } else {
    it->second = std::move(kept);
  }
  RebuildActionCache(actionKey);
}

void InputSystem::UnbindActionGamepad(const std::string& action) {
  const std::string actionKey = MakeKey(action);
  const auto it = actions_.find(actionKey);
  if (it == actions_.end()) return;

  std::vector<std::string> kept;
  kept.reserve(it->second.size());
  for (const auto& entry : it->second) {
    const std::string_view keyToken = ResolveKeyToken(entry);
    if (keyToken.empty()) continue;
    kept.push_back(ResolveGamepadToken(entry).empty() ? entry : ("key:" + std::string(keyToken)));
  }
  if (kept.empty()) {
    actions_.erase(it);
  } else {
    it->second = std::move(kept);
  }
  RebuildActionCache(actionKey);
}

std::vector<std::string> InputSystem::GetActionKeyBindings(const std::string& action) const {
  std::vector<std::string> out;
  const auto it = actions_.find(MakeKey(action));
  if (it == actions_.end()) return out;
  for (const auto& entry : it->second) {
    const std::string_view keyToken = ResolveKeyToken(entry);
    if (keyToken.empty()) continue;
    const std::string keyStr(keyToken);
    if (std::ranges::find(out, keyStr) == out.end()) {
      out.push_back(keyStr);
    }
  }
  return out;
}

std::vector<std::string> InputSystem::GetActionGamepadBindings(const std::string& action) const {
  std::vector<std::string> out;
  const auto it = actions_.find(MakeKey(action));
  if (it == actions_.end()) return out;
  for (const auto& entry : it->second) {
    const std::string_view padToken = ResolveGamepadToken(entry);
    if (padToken.empty()) continue;
    const std::string canon = CanonicalizeGamepadButton(padToken);
    if (std::ranges::find(out, canon) == out.end()) {
      out.push_back(canon);
    }
  }
  return out;
}

std::vector<std::string> InputSystem::GetBoundActions() const {
  std::vector<std::string> out;
  out.reserve(actions_.size());
  for (const auto& [action, _] : actions_) {
    out.push_back(action);
  }
  std::ranges::sort(out);
  return out;
}

bool InputSystem::IsActionDown(const std::string& action) const {
  return MatchesCachedAction(action, heldScancodes_, heldGamepadButtons_);
}

bool InputSystem::IsActionPressed(const std::string& action) const {
  return MatchesCachedAction(action, simEdgePhase_ ? simPressedScancodes_ : pressedScancodes_,
                             simEdgePhase_ ? simPressedGamepadButtons_ : pressedGamepadButtons_);
}

bool InputSystem::IsActionReleased(const std::string& action) const {
  return MatchesCachedAction(action, simEdgePhase_ ? simReleasedScancodes_ : releasedScancodes_,
                             simEdgePhase_ ? simReleasedGamepadButtons_ : releasedGamepadButtons_);
}

bool InputSystem::Rumble(const float lowFreq, const float highFreq, const Uint32 durationMs) {
  SDL_Gamepad* pad = FindActiveGamepad();
  if (pad == nullptr) return false;
  const auto low = static_cast<Uint16>(std::lround(std::clamp(lowFreq, 0.0f, 1.0f) * 65535.0f));
  const auto high = static_cast<Uint16>(std::lround(std::clamp(highFreq, 0.0f, 1.0f) * 65535.0f));
  return SDL_RumbleGamepad(pad, low, high, durationMs);
}

bool InputSystem::RumbleTriggers(const float left, const float right, const Uint32 durationMs) {
  SDL_Gamepad* pad = FindActiveGamepad();
  if (pad == nullptr) return false;
  const auto leftU16 = static_cast<Uint16>(std::lround(std::clamp(left, 0.0f, 1.0f) * 65535.0f));
  const auto rightU16 = static_cast<Uint16>(std::lround(std::clamp(right, 0.0f, 1.0f) * 65535.0f));
  return SDL_RumbleGamepadTriggers(pad, leftU16, rightU16, durationMs);
}

// NOLINTNEXTLINE(modernize-use-string-view) -- public API consumed by InputSystemLuaBinding.cpp
std::string InputSystem::GetGamepadType() const {
  SDL_Gamepad* pad = FindActiveGamepad();
  if (pad == nullptr) return "none";

  constexpr Uint16 kValveVid = 0x28DE;
  constexpr Uint16 kSteamDeckPid = 0x1205;
  if (SDL_GetGamepadVendor(pad) == kValveVid && SDL_GetGamepadProduct(pad) == kSteamDeckPid) {
    return "steam_deck";
  }
  if (const char* name = SDL_GetGamepadName(pad); name != nullptr) {
    const std::string lowerName = MakeKey(name);
    if (lowerName.find("steam deck") != std::string::npos || lowerName.find("steamdeck") != std::string::npos) {
      return "steam_deck";
    }
  }

  switch (SDL_GetGamepadType(pad)) {
    case SDL_GAMEPAD_TYPE_XBOX360:
    case SDL_GAMEPAD_TYPE_XBOXONE:
      return "xbox";
    case SDL_GAMEPAD_TYPE_PS3:
    case SDL_GAMEPAD_TYPE_PS4:
    case SDL_GAMEPAD_TYPE_PS5:
      return "playstation";
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
      return "nintendo";
    default:
      return "generic";
  }
}

std::string InputSystem::GetButtonLabel(const std::string& button) const {
  const std::string canon = CanonicalizeGamepadButton(button);
  if (canon.empty()) return {};

  if (SDL_Gamepad* pad = FindActiveGamepad(); pad != nullptr) {
    if (const SDL_GamepadButton sdlBtn = CanonicalToSdlGamepadButton(canon); sdlBtn != SDL_GAMEPAD_BUTTON_INVALID) {
      const std::string label = SdlButtonLabelToString(SDL_GetGamepadButtonLabel(pad, sdlBtn));
      if (!label.empty()) return label;
    }
  }
  return FallbackGamepadButtonLabel(canon, GetGamepadType());
}

bool InputSystem::Unsubscribe(const uint64_t id) {
  if (id == 0) return false;
  return RemoveOnKeyDown(id) || RemoveOnKeyUp(id) || RemoveOnMouseDown(id) || RemoveOnMouseUp(id) ||
         RemoveOnMouseWheel(id) || RemoveOnGamepadDown(id) || RemoveOnGamepadUp(id) ||
         RemoveOnGamepadDisconnected(id) || RemoveOnWindowFocusChanged(id);
}

void InputSystem::BeginRebindCapture(sol::protected_function callback) {
  for (size_t i = 0; i < gamepadAxes_.size(); ++i) {
    const bool isTrigger = (i == static_cast<size_t>(SDL_GAMEPAD_AXIS_LEFT_TRIGGER) ||
                            i == static_cast<size_t>(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
    const float threshold = isTrigger ? 0.40f : 0.50f;
    rebindInitialAxisHigh_[i] = std::abs(gamepadAxes_[i]) >= threshold;
  }
  ClearHeldInputs();
  rebindCallback_ = std::move(callback);
  rebindCaptureActive_ = (rebindCallback_.valid() && rebindCallback_ != sol::lua_nil);
  rebindConsumedThisFrame_ = false;
}

void InputSystem::CancelRebindCapture() {
  rebindCaptureActive_ = false;
  rebindConsumedThisFrame_ = false;
  rebindCallback_ = sol::lua_nil;
  rebindInitialAxisHigh_.fill(false);
}

void InputSystem::DeliverRebindCapture(const std::string& device, const std::string& code, const std::string& display) {
  sol::protected_function cb = std::move(rebindCallback_);
  rebindCallback_ = sol::lua_nil;
  rebindCaptureActive_ = false;
  rebindConsumedThisFrame_ = true;
  rebindInitialAxisHigh_.fill(false);
  if (!cb.valid() || cb == sol::lua_nil) return;

  sol::state_view lua(cb.lua_state());
  sol::table resultTbl = lua.create_table();
  resultTbl["device"] = device;
  resultTbl["code"] = code;
  resultTbl["display"] = display;
  auto res = cb(resultTbl);
  if (!res.valid()) {
    const sol::error err = res;
    Logger::ErrorLua(std::string(err.what()));
  }
}

void InputSystem::ApplyEffectiveCursorVisibility() const {
  if ((SDL_WasInit(SDL_INIT_VIDEO) & SDL_INIT_VIDEO) == 0) return;
  if (IsEffectiveCursorVisible()) {
    SDL_ShowCursor();
  } else {
    SDL_HideCursor();
  }
}

void InputSystem::SetCursorVisible(const bool visible) {
  desiredCursorVisible_ = visible;
  ApplyEffectiveCursorVisibility();
}

bool InputSystem::SetSystemCursor(const std::string_view name) {
  const std::string lower = MakeKey(std::string(TrimAsciiSv(name)));
  const auto sysId = ResolveSystemCursorId(lower);
  if (!sysId.has_value()) {
    return false;
  }
  if ((SDL_WasInit(SDL_INIT_VIDEO) & SDL_INIT_VIDEO) != 0) {
    SDL_Cursor* created = SDL_CreateSystemCursor(*sysId);
    if (created != nullptr) {
      SDL_SetCursor(created);
      activeCursor_.reset(created);
    }
  }
  cursorStyle_ = (lower == "arrow")   ? "default"
                 : (lower == "hand")  ? "pointer"
                 : (lower == "ibeam") ? "text"
                 : (lower == "busy")  ? "wait"
                                      : lower;
  return true;
}

bool InputSystem::SetCustomCursor(const std::string& assetOrPath, const int hotX, const int hotY,
                                  const AssetManager* assetManager, const std::string& projectPath) {
  if (assetOrPath.empty()) return false;
  SDL_IOStream* io = OpenCursorAssetIO(assetOrPath, assetManager, projectPath);
  if (io == nullptr) {
    Logger::Warn("set_custom_cursor: failed to open '" + assetOrPath + "'");
    return false;
  }
  SDL_Surface* surface = IMG_Load_IO(io, true);
  if (surface == nullptr) {
    Logger::Warn("set_custom_cursor: failed to decode image '" + assetOrPath + "': " + std::string(SDL_GetError()));
    return false;
  }
  const int clampedHotX = std::clamp(hotX, 0, std::max(0, surface->w - 1));
  const int clampedHotY = std::clamp(hotY, 0, std::max(0, surface->h - 1));
  bool ok = true;
  if ((SDL_WasInit(SDL_INIT_VIDEO) & SDL_INIT_VIDEO) != 0) {
    SDL_Cursor* created = SDL_CreateColorCursor(surface, clampedHotX, clampedHotY);
    if (created == nullptr) {
      Logger::Warn("set_custom_cursor: SDL_CreateColorCursor failed: " + std::string(SDL_GetError()));
      ok = false;
    } else {
      SDL_SetCursor(created);
      activeCursor_.reset(created);
    }
  }
  SDL_DestroySurface(surface);
  if (ok) {
    cursorStyle_ = "custom";
  }
  return ok;
}

void InputSystem::ResetCursor() {
  if ((SDL_WasInit(SDL_INIT_VIDEO) & SDL_INIT_VIDEO) != 0) {
    if (SDL_Cursor* defCursor = SDL_GetDefaultCursor(); defCursor != nullptr) {
      SDL_SetCursor(defCursor);
    }
  }
  activeCursor_.reset();
  cursorStyle_ = "default";
  desiredCursorVisible_ = true;
  cursorTempRestoredForFocusLoss_ = false;
  ApplyEffectiveCursorVisibility();
}

void InputSystem::OnWindowFocusLost() {
  cursorTempRestoredForFocusLoss_ = true;
  ApplyEffectiveCursorVisibility();
}

void InputSystem::OnWindowFocusGained() {
  cursorTempRestoredForFocusLoss_ = false;
  ApplyEffectiveCursorVisibility();
}
