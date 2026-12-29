#pragma once

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <cctype>
#include <cstdint>
#include <glm/glm.hpp>
#include <memory>
#include <sol/sol.hpp>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ECS/Registry.h"
#include "EventBus/EventBus.h"
#include "Events/GamepadButtonEvent.h"
#include "Events/KeyInputEvent.h"
#include "Events/MouseInputEvent.h"
#include "Events/MouseWheelEvent.h"
#include "Events/WindowLifecycleEvent.h"
#include "General/Logger.h"

class AssetManager;

// Per-frame input state machine: physical scancode held/pressed/released sets for keys, mouse
// buttons, accumulated mouse wheel delta, action map (named action -> list of inputs), gamepad
// state/rumble/active-pad tracking, modal rebind capture, cursor visibility/style management,
// and script-installed callbacks with unsubscribe handles.
class InputSystem {
 public:
  InputSystem() {
    keyAliases_["ctrl"] = {"left ctrl", "right ctrl", "ctrl"};
    keyAliases_["shift"] = {"left shift", "right shift", "shift"};
    keyAliases_["alt"] = {"left alt", "right alt", "alt"};
    keyAliases_["enter"] = {"return", "enter", "keypad enter"};
    keyAliases_["return"] = {"return", "enter", "keypad enter"};
    keyAliases_["esc"] = {"escape", "esc"};
    keyAliases_["escape"] = {"escape", "esc"};
    keyAliases_["grave"] = {"`", "grave"};
    keyAliases_["`"] = {"`", "grave"};
    InitGamepadAliases();
  }

  static std::string MakeKey(const std::string& key) {
    std::string lower = key;
    std::ranges::transform(lower, lower.begin(),
                           [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower;
  }

  void SubscribeToEvents(const std::unique_ptr<EventBus>& eventBus, Registry* registry) {
    registry_ = registry;
    eventBus_ = eventBus.get();
    subscriptions_.clear();
    subscriptions_.push_back(eventBus->SubscribeEvent<InputSystem, KeyInputEvent>(this, &InputSystem::OnKeyInput));
    subscriptions_.push_back(eventBus->SubscribeEvent<InputSystem, MouseInputEvent>(this, &InputSystem::OnMouseInput));
    subscriptions_.push_back(eventBus->SubscribeEvent<InputSystem, MouseWheelEvent>(this, &InputSystem::OnMouseWheel));
    subscriptions_.push_back(
        eventBus->SubscribeEvent<InputSystem, GamepadButtonEvent>(this, &InputSystem::OnGamepadButton));
    subscriptions_.push_back(
        eventBus->SubscribeEvent<InputSystem, WindowLifecycleEvent>(this, &InputSystem::OnWindowLifecycle));
  }

  // Called near the top of Game::Update so polling APIs see a fresh cursor position
  // for systems that run this frame. Reads viewport + window dims to map raw SDL coords
  // to game-space (letterboxing and viewport scaling would alias raw coords).
  void BeginFrame();

  // Controls whether edge queries (Is*Pressed, Is*Released, WheelDx/Dy) read from the
  // latched simulation edge buffer (true, during Simulation steps) or the per-frame buffer
  // (false, during Presentation/UI and standalone tests).
  void SetSimEdgePhase(const bool inSimPhase) noexcept { simEdgePhase_ = inSimPhase; }
  [[nodiscard]] bool IsSimEdgePhase() const noexcept { return simEdgePhase_; }

  // Clears only the simulation edge latch. Called immediately after Simulation step 0 so
  // multi-step catch-up frames (steps > 1) never double-fire a single press/release/wheel edge.
  void ClearSimEdgeInput() {
    simPressedScancodes_.reset();
    simReleasedScancodes_.reset();
    simPressedMouseButtons_.clear();
    simReleasedMouseButtons_.clear();
    simPressedGamepadButtons_.clear();
    simReleasedGamepadButtons_.clear();
    simWheelDx_ = 0.0f;
    simWheelDy_ = 0.0f;
  }

  // Clears only the per-frame edge signals (leaving the simulation latch intact across 0-step
  // frames so fixed-step simulation never drops a single-frame tap).
  void ClearFrameEdgeInput() {
    pressedScancodes_.reset();
    releasedScancodes_.reset();
    pressedMouseButtons_.clear();
    releasedMouseButtons_.clear();
    pressedGamepadButtons_.clear();
    releasedGamepadButtons_.clear();
    wheelDx_ = 0.0f;
    wheelDy_ = 0.0f;
    rebindConsumedThisFrame_ = false;
  }

  // Called at the end of Game::Update - pressed/released are per-frame edges, wheel
  // delta is a per-frame accumulator. Clears both frame and simulation edge buffers.
  void ClearPerFrameInput() {
    ClearFrameEdgeInput();
    ClearSimEdgeInput();
  }

  // Clears all held/pressed/released input state, analog axes, trigger latches, and wheel deltas
  // without touching action bindings or Lua callbacks. Called on focus-lost, minimize, and overlay
  // activation to prevent sticky inputs.
  void ClearHeldInputs() {
    ClearPerFrameInput();
    heldScancodes_.reset();
    heldMouseButtons_.clear();
    heldGamepadButtons_.clear();
    gamepadAxes_.fill(0.0f);
    triggerDigitalDown_.fill(false);
  }

  // Called by Game on scene unload to drop callbacks/bindings owned by the previous scene's
  // scripts. Held state is also cleared so a tap during a transition doesn't stick.
  void ResetLuaState() {
    onKeyDown_.clear();
    onKeyUp_.clear();
    onMouseDown_.clear();
    onMouseUp_.clear();
    onMouseWheel_.clear();
    onGamepadDown_.clear();
    onGamepadUp_.clear();
    onGamepadDisconnected_.clear();
    onWindowFocusChanged_.clear();
    CancelRebindCapture();
    ClearHeldInputs();
  }

  void ClearAllBindings() {
    actions_.clear();
    actionCache_.clear();
  }

  void SyncConnectedGamepads();
  void OnGamepadAdded(SDL_JoystickID id, SDL_Gamepad* pad = nullptr);
  void OnGamepadRemoved(SDL_JoystickID id);
  void NoteGamepadActivity(SDL_JoystickID id);
  void RegisterVirtualGamepad(SDL_JoystickID id);
  [[nodiscard]] SDL_JoystickID ActiveGamepadId() const noexcept { return activeGamepadId_; }

  [[nodiscard]] static SDL_Scancode ResolveScancode(std::string_view raw);
  [[nodiscard]] static SDL_Scancode ResolveEventScancode(const KeyInputEvent& event) noexcept;
  [[nodiscard]] static std::string ScancodeToCanonicalName(SDL_Scancode scancode);
  [[nodiscard]] static std::string GetKeyDisplayName(std::string_view scancodeName);
  [[nodiscard]] std::string GetActionDisplayName(const std::string& action,
                                                 std::string_view preferredDevice = {}) const;

  [[nodiscard]] static std::string_view LookupCanonicalGamepadButton(std::string_view lower) noexcept;
  [[nodiscard]] static std::string CanonicalizeGamepadButton(std::string_view raw);
  [[nodiscard]] static std::string CanonicalizeKeyName(std::string_view raw);

#ifndef OCTARINE_SHIPPED
  // Diagnostic logging for input events in dev builds. Gated behind EngineOptions::logInputEvents.
  [[nodiscard]] bool ShouldLogInput() const;
#endif

  // Accessors used by Lua/Bindings/InputSystemLuaBinding.cpp. Plain getters / mutators so the
  // binding lambdas can read state and append callbacks without poking at internals directly.
  [[nodiscard]] Registry* GetRegistry() const { return registry_; }
  [[nodiscard]] float MouseX() const { return mouseX_; }
  [[nodiscard]] float MouseY() const { return mouseY_; }
  [[nodiscard]] float WheelDx() const { return simEdgePhase_ ? simWheelDx_ : wheelDx_; }
  [[nodiscard]] float WheelDy() const { return simEdgePhase_ ? simWheelDy_ : wheelDy_; }

  [[nodiscard]] bool IsKeyDown(const std::string& key) const;
  [[nodiscard]] bool IsKeyPressed(const std::string& key) const;
  [[nodiscard]] bool IsKeyReleased(const std::string& key) const;
  [[nodiscard]] bool IsMouseDown(int btn) const;
  [[nodiscard]] bool IsMousePressed(int btn) const;
  [[nodiscard]] bool IsMouseReleased(int btn) const;
  [[nodiscard]] bool IsActionDown(const std::string& action) const;
  [[nodiscard]] bool IsActionPressed(const std::string& action) const;
  [[nodiscard]] bool IsActionReleased(const std::string& action) const;

  [[nodiscard]] bool IsGamepadButtonDown(const std::string& button) const;
  [[nodiscard]] bool IsGamepadButtonPressed(const std::string& button) const;
  [[nodiscard]] bool IsGamepadButtonReleased(const std::string& button) const;
  [[nodiscard]] bool IsGamepadConnected() const;
  void SetGamepadAxis(SDL_GamepadAxis axis, float normalizedValue);
  [[nodiscard]] float GamepadAxis(const std::string& axisName, float deadzone = 0.15f) const;
  [[nodiscard]] glm::vec2 GamepadStick(const std::string& stickName, float deadzone = 0.18f) const;
  bool Rumble(float lowFreq, float highFreq, Uint32 durationMs);
  bool RumbleTriggers(float left, float right, Uint32 durationMs);
  [[nodiscard]] std::string GetGamepadType() const;
  [[nodiscard]] std::string GetButtonLabel(const std::string& button) const;

  [[nodiscard]] bool MatchesGamepadAlias(const std::string& requested, const std::string& actual) const;
  [[nodiscard]] bool MatchesKeyAlias(const std::string& requested, const std::string& actual) const;
  [[nodiscard]] bool IsActionBoundToKey(const std::string& action, const std::string& key) const;
  [[nodiscard]] bool IsActionBoundToGamepadButton(const std::string& action, const std::string& button) const;
  [[nodiscard]] bool IsActionBoundToInput(const std::string& action, const std::string& input) const;

  void Bind(const std::string& action, const std::string& key);
  void Unbind(const std::string& action, const std::string& key);
  // Clear all bindings for an action; the Lua `input.unbind(action)` form (no key arg) maps to this.
  void UnbindAction(const std::string& action) {
    const std::string key = MakeKey(action);
    actions_.erase(key);
    actionCache_.erase(key);
  }

  void BindKey(const std::string& action, const std::string& key);
  void UnbindKey(const std::string& action, const std::string& key);
  void UnbindActionKeys(const std::string& action);
  void BindGamepad(const std::string& action, const std::string& button);
  void UnbindGamepad(const std::string& action, const std::string& button);
  void UnbindActionGamepad(const std::string& action);
  [[nodiscard]] std::vector<std::string> GetActionKeyBindings(const std::string& action) const;
  [[nodiscard]] std::vector<std::string> GetActionGamepadBindings(const std::string& action) const;
  [[nodiscard]] std::vector<std::string> GetBoundActions() const;

  uint64_t AddOnKeyDown(sol::protected_function fn) { return AddCallback(onKeyDown_, std::move(fn)); }
  uint64_t AddOnKeyUp(sol::protected_function fn) { return AddCallback(onKeyUp_, std::move(fn)); }
  uint64_t AddOnMouseDown(sol::protected_function fn) { return AddCallback(onMouseDown_, std::move(fn)); }
  uint64_t AddOnMouseUp(sol::protected_function fn) { return AddCallback(onMouseUp_, std::move(fn)); }
  uint64_t AddOnMouseWheel(sol::protected_function fn) { return AddCallback(onMouseWheel_, std::move(fn)); }
  uint64_t AddOnGamepadDown(sol::protected_function fn) { return AddCallback(onGamepadDown_, std::move(fn)); }
  uint64_t AddOnGamepadUp(sol::protected_function fn) { return AddCallback(onGamepadUp_, std::move(fn)); }
  uint64_t AddOnGamepadDisconnected(sol::protected_function fn) {
    return AddCallback(onGamepadDisconnected_, std::move(fn));
  }
  uint64_t AddOnWindowFocusChanged(sol::protected_function fn) {
    return AddCallback(onWindowFocusChanged_, std::move(fn));
  }

  bool RemoveOnKeyDown(const uint64_t id) { return RemoveCallback(onKeyDown_, id); }
  bool RemoveOnKeyUp(const uint64_t id) { return RemoveCallback(onKeyUp_, id); }
  bool RemoveOnMouseDown(const uint64_t id) { return RemoveCallback(onMouseDown_, id); }
  bool RemoveOnMouseUp(const uint64_t id) { return RemoveCallback(onMouseUp_, id); }
  bool RemoveOnMouseWheel(const uint64_t id) { return RemoveCallback(onMouseWheel_, id); }
  bool RemoveOnGamepadDown(const uint64_t id) { return RemoveCallback(onGamepadDown_, id); }
  bool RemoveOnGamepadUp(const uint64_t id) { return RemoveCallback(onGamepadUp_, id); }
  bool RemoveOnGamepadDisconnected(const uint64_t id) { return RemoveCallback(onGamepadDisconnected_, id); }
  bool RemoveOnWindowFocusChanged(const uint64_t id) { return RemoveCallback(onWindowFocusChanged_, id); }
  bool Unsubscribe(uint64_t id);

  void BeginRebindCapture(sol::protected_function callback);
  void CancelRebindCapture();
  [[nodiscard]] bool IsRebindCaptureActive() const noexcept { return rebindCaptureActive_; }
  [[nodiscard]] bool IsRebindBlockingInput() const noexcept { return rebindCaptureActive_ || rebindConsumedThisFrame_; }

  // Mouse cursor visibility and style management.
  void SetCursorVisible(bool visible);
  [[nodiscard]] bool IsCursorVisible() const noexcept { return desiredCursorVisible_; }
  [[nodiscard]] bool IsEffectiveCursorVisible() const noexcept {
    return desiredCursorVisible_ || cursorTempRestoredForFocusLoss_;
  }
  bool SetSystemCursor(std::string_view name);
  bool SetCustomCursor(const std::string& assetOrPath, int hotX, int hotY, const AssetManager* assetManager = nullptr,
                       const std::string& projectPath = {});
  void ResetCursor();
  [[nodiscard]] const std::string& CurrentCursorStyle() const noexcept { return cursorStyle_; }
  void OnWindowFocusLost();
  void OnWindowFocusGained();

  [[nodiscard]] bool IsWindowFocused() const noexcept {
    return windowFocused_ && !windowMinimized_ && !externalOverlayActive_;
  }
  [[nodiscard]] bool IsWindowMinimized() const noexcept { return windowMinimized_; }

 private:
  struct CallbackEntry {
    uint64_t id = 0;
    sol::protected_function fn;
  };

  struct SdlCursorDeleter {
    void operator()(SDL_Cursor* cursor) const noexcept {
      if (cursor != nullptr) {
        SDL_DestroyCursor(cursor);
      }
    }
  };

  void OnKeyInput(const KeyInputEvent& event);
  void OnMouseInput(const MouseInputEvent& event);
  void OnMouseWheel(const MouseWheelEvent& event);
  void OnGamepadButton(const GamepadButtonEvent& event);
  void OnWindowLifecycle(const WindowLifecycleEvent& event);
  void InitGamepadAliases();
  void PollGamepadAxes();
  void UpdateTriggerDigitalState(SDL_GamepadAxis axis, float normalizedValue);
  void HandleGamepadAxisRebindCapture(SDL_GamepadAxis axis, bool isTrigger, float clamped);
  void ApplyKeyScancodeTransition(size_t idx, const std::string& key, bool isPressed);
  void ApplyGamepadButtonState(const std::string& btn, bool isPressed);
  void DeliverRebindCapture(const std::string& device, const std::string& code, const std::string& display);
  void ApplyEffectiveCursorVisibility() const;
  [[nodiscard]] bool IsViewportFocused() const;
  [[nodiscard]] bool HasExplicitKeyAlias(const std::string& lhs, const std::string& rhs) const;

  uint64_t AddCallback(std::vector<CallbackEntry>& list, sol::protected_function fn) {
    const uint64_t id = nextCallbackId_++;
    list.push_back(CallbackEntry{id, std::move(fn)});
    return id;
  }

  static bool RemoveCallback(std::vector<CallbackEntry>& list, const uint64_t id) {
    if (id == 0) return false;
    const auto erased = std::erase_if(list, [id](const CallbackEntry& entry) { return entry.id == id; });
    return erased > 0;
  }

  template <typename... Args>
  static void Dispatch(const std::vector<CallbackEntry>& entries, const Args&... args) {
    if (entries.empty()) return;
    // Copy so a callback can safely unsubscribe during dispatch.
    const auto snapshot = entries;  // NOLINT(performance-unnecessary-copy-initialization) -- re-entrancy snapshot
    for (const auto& entry : snapshot) {
      if (entry.fn == sol::lua_nil) continue;
      auto result = entry.fn(args...);
      if (!result.valid()) {
        const sol::error err = result;
        Logger::ErrorLua(std::string(err.what()));
      }
    }
  }

  struct CachedActionBindings {
    std::vector<SDL_Scancode> scancodes;
    std::vector<std::string> gamepadButtons;
  };

  void RebuildActionCache(const std::string& actionKey);
  [[nodiscard]] bool MatchesCachedAction(const std::string& action, const std::bitset<SDL_SCANCODE_COUNT>& keySet,
                                         const std::unordered_set<std::string>& padSet) const;

  [[nodiscard]] bool MatchesScancodeSet(std::string_view key, const std::bitset<SDL_SCANCODE_COUNT>& set) const;
  [[nodiscard]] bool MatchesGamepadSet(const std::string& button, const std::unordered_set<std::string>& set) const;
  [[nodiscard]] std::string_view ResolveKeyToken(std::string_view token) const;
  [[nodiscard]] std::string_view ResolveGamepadToken(std::string_view token) const;
  [[nodiscard]] SDL_Gamepad* FindActiveGamepad() const noexcept;
#ifndef OCTARINE_SHIPPED
  void WarnUnknownToken(std::string_view kind, std::string_view token) const;
#endif

  template <typename Pred>
  bool AnyBoundKey(const std::string& action, Pred&& pred) const {
    const auto it = actions_.find(MakeKey(action));
    if (it == actions_.end()) return false;
    return std::ranges::any_of(it->second, std::forward<Pred>(pred));
  }

  Registry* registry_ = nullptr;
  EventBus* eventBus_ = nullptr;
  // One handle per SubscribeToEvents subscription; their destructors drop the bus callbacks when
  // this system is torn down, regardless of whether the bus outlives it.
  std::vector<EventBus::SubscriptionHandle> subscriptions_;
  std::bitset<SDL_SCANCODE_COUNT> pressedScancodes_;
  std::bitset<SDL_SCANCODE_COUNT> releasedScancodes_;
  std::bitset<SDL_SCANCODE_COUNT> heldScancodes_;
  std::bitset<SDL_SCANCODE_COUNT> simPressedScancodes_;
  std::bitset<SDL_SCANCODE_COUNT> simReleasedScancodes_;
  std::unordered_map<std::string, std::unordered_set<std::string>> keyAliases_;

  std::unordered_set<int> pressedMouseButtons_;
  std::unordered_set<int> releasedMouseButtons_;
  std::unordered_set<int> heldMouseButtons_;
  std::unordered_set<int> simPressedMouseButtons_;
  std::unordered_set<int> simReleasedMouseButtons_;

  std::unordered_set<std::string> pressedGamepadButtons_;
  std::unordered_set<std::string> releasedGamepadButtons_;
  std::unordered_set<std::string> heldGamepadButtons_;
  std::unordered_set<std::string> simPressedGamepadButtons_;
  std::unordered_set<std::string> simReleasedGamepadButtons_;
  struct ConnectedGamepad {
    SDL_JoystickID id = 0;
    SDL_Gamepad* handle = nullptr;
  };
  std::vector<ConnectedGamepad> connectedGamepads_;
  SDL_JoystickID activeGamepadId_ = 0;
  std::unordered_map<std::string, std::unordered_set<std::string>> gamepadAliases_;
  std::array<float, SDL_GAMEPAD_AXIS_COUNT> gamepadAxes_{};
  std::array<bool, 2> triggerDigitalDown_{false, false};
#ifndef OCTARINE_SHIPPED
  mutable std::unordered_set<std::string> warnedUnknownTokens_;
#endif

  float mouseX_ = 0.0f;
  float mouseY_ = 0.0f;
  float wheelDx_ = 0.0f;
  float wheelDy_ = 0.0f;
  float simWheelDx_ = 0.0f;
  float simWheelDy_ = 0.0f;
  bool simEdgePhase_ = false;

  std::unordered_map<std::string, std::vector<std::string>> actions_;
  std::unordered_map<std::string, CachedActionBindings> actionCache_;

  uint64_t nextCallbackId_ = 1;
  std::vector<CallbackEntry> onKeyDown_;
  std::vector<CallbackEntry> onKeyUp_;
  std::vector<CallbackEntry> onMouseDown_;
  std::vector<CallbackEntry> onMouseUp_;
  std::vector<CallbackEntry> onMouseWheel_;
  std::vector<CallbackEntry> onGamepadDown_;
  std::vector<CallbackEntry> onGamepadUp_;
  std::vector<CallbackEntry> onGamepadDisconnected_;
  std::vector<CallbackEntry> onWindowFocusChanged_;

  bool rebindCaptureActive_ = false;
  bool rebindConsumedThisFrame_ = false;
  sol::protected_function rebindCallback_;
  std::array<bool, SDL_GAMEPAD_AXIS_COUNT> rebindInitialAxisHigh_{};

  bool desiredCursorVisible_ = true;
  bool cursorTempRestoredForFocusLoss_ = false;
  std::string cursorStyle_ = "default";
  std::unique_ptr<SDL_Cursor, SdlCursorDeleter> activeCursor_;

  bool windowFocused_ = true;
  bool windowMinimized_ = false;
  bool externalOverlayActive_ = false;
};
