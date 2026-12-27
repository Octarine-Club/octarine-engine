#pragma once

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <sol/sol.hpp>
#include <string>
#include <utility>
#include <vector>

#include "Audio/AudioGainRegistry.h"
#include "Components/BoxColliderComponent.h"
#include "Components/CameraComponents.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/UIButtonComponent.h"
#include "Components/UIDropdownComponent.h"
#include "Components/UIFocusComponent.h"
#include "Components/UIOverlayPortalComponent.h"
#include "Components/UIRectComponent.h"
#include "Components/UIScrollComponent.h"
#include "Components/UITextInputComponent.h"
#include "Components/UITooltipComponent.h"
#include "Components/ViewportInfo.h"
#include "ECS/Query.h"
#include "ECS/Registry.h"
#include "EventBus/EventBus.h"
#include "Events/AudioPlayEvent.h"
#include "Events/GamepadButtonEvent.h"
#include "Events/KeyInputEvent.h"
#include "Events/MouseInputEvent.h"
#include "Events/MouseWheelEvent.h"
#include "Events/TextInputEvent.h"
#include "Events/WindowLifecycleEvent.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "General/Logger.h"
#include "Renderer/RenderQueue.h"
#include "Systems/InputSystem.h"
#include "Systems/KDTreeCollisionSystem.h"
#include "Systems/RenderUIPrimitiveSystem.h"

class UIButtonSystem {
 public:
  void Init(Registry* registry, const std::unique_ptr<EventBus>& eventBus) {
    registry_ = registry;
    event_bus_ = eventBus.get();
    if (registry_) {
      mouseQuery_ =
          registry_->CreateQuery<UIButtonComponent, Opt<GlobalTransformComponent>, Opt<BoxColliderComponent>>();
      buttonQuery_ = registry_->CreateQuery<UIButtonComponent>();
      focusQuery_ = registry_->CreateQuery<UIFocusComponent>();
      scrollQuery_ = registry_->CreateQuery<UIRectComponent, UIScrollComponent>();
      pointerBlockQuery_ = registry_->CreateQuery<UIRectComponent>();
      tooltipQuery_ = registry_->CreateQuery<UITooltipComponent>();
      dropdownQuery_ = registry_->CreateQuery<UIDropdownComponent>();
    }
    subscriptions_.clear();
    subscriptions_.push_back(
        eventBus->SubscribeEvent<UIButtonSystem, MouseInputEvent>(this, &UIButtonSystem::OnMouseInput));
    subscriptions_.push_back(
        eventBus->SubscribeEvent<UIButtonSystem, KeyInputEvent>(this, &UIButtonSystem::OnKeyInput));
    subscriptions_.push_back(
        eventBus->SubscribeEvent<UIButtonSystem, GamepadButtonEvent>(this, &UIButtonSystem::OnGamepadButton));
    subscriptions_.push_back(
        eventBus->SubscribeEvent<UIButtonSystem, MouseWheelEvent>(this, &UIButtonSystem::OnMouseWheel));
    subscriptions_.push_back(
        eventBus->SubscribeEvent<UIButtonSystem, WindowLifecycleEvent>(this, &UIButtonSystem::OnWindowLifecycle));
    subscriptions_.push_back(
        eventBus->SubscribeEvent<UIButtonSystem, TextInputEvent>(this, &UIButtonSystem::OnTextInput));
    subscriptions_.push_back(
        eventBus->SubscribeEvent<UIButtonSystem, TextEditingEvent>(this, &UIButtonSystem::OnTextEditing));
  }

  void ClearHoverState() {
    if (registry_ && !buttonQuery_) {
      buttonQuery_ = registry_->CreateQuery<UIButtonComponent>();
    }
    if (!buttonQuery_) return;
    buttonQuery_->Update();
    buttonQuery_->ForEach([](const Entity /*entity*/, UIButtonComponent& button) {
      button.isHovered = false;
      button.isPressed = false;
    });
  }

  void OnWindowFocusLost() {
    ClearHoverState();
    BlurTextInput();
    CloseAllDropdowns(false);
    analogNavDir_ = {0, 0};
    analogNavTimer_ = 0.0f;
  }

  void OnSceneUnload() {
    ClearHoverState();
    BlurTextInput();
    CloseAllDropdowns(false);
    hasMousePos_ = false;
  }

  [[nodiscard]] bool HasActiveTextInput() const {
    if (!registry_ || activeTextInput_.GetId() == static_cast<std::uint32_t>(-1)) return false;
    if (!registry_->IsAlive(activeTextInput_) || !registry_->HasComponent<UITextInputComponent>(activeTextInput_)) {
      return false;
    }
    const auto& ti = registry_->GetComponent<UITextInputComponent>(activeTextInput_);
    return ti.isFocused && IsButtonVisible(activeTextInput_);
  }

  [[nodiscard]] Entity ActiveTextInputEntity() const noexcept { return activeTextInput_; }
  [[nodiscard]] bool IsPlatformTextInputActive() const noexcept { return platformTextInputActive_; }
  [[nodiscard]] std::uint64_t TextInputStartCount() const noexcept { return textInputStartCount_; }
  [[nodiscard]] std::uint64_t TextInputStopCount() const noexcept { return textInputStopCount_; }

  void BlurTextInput() {
    if (registry_ && activeTextInput_.GetId() != static_cast<std::uint32_t>(-1) &&
        registry_->IsAlive(activeTextInput_)) {
      if (registry_->HasComponent<UITextInputComponent>(activeTextInput_)) {
        auto& ti = registry_->GetComponent<UITextInputComponent>(activeTextInput_);
        ti.isFocused = false;
        ti.compositionText.clear();
        ti.compositionStart = 0;
        ti.compositionLength = 0;
        ti.ClearSelection();
        RefreshTextInputDisplay(activeTextInput_, ti);
      }
      if (registry_->HasComponent<UIFocusComponent>(activeTextInput_)) {
        registry_->GetComponent<UIFocusComponent>(activeTextInput_).isFocused = false;
      }
    }
    activeTextInput_ = Entity{static_cast<EcsId>(-1)};
    StopPlatformTextInput();
  }

  void OpenDropdown(const Entity dropdownEntity) {
    if (!registry_ || !registry_->IsAlive(dropdownEntity) ||
        !registry_->HasComponent<UIDropdownComponent>(dropdownEntity)) {
      return;
    }
    CloseAllDropdowns(false);
    auto& dd = registry_->GetComponent<UIDropdownComponent>(dropdownEntity);
    dd.isOpen = true;
    dd.highlightedIndex = dd.options.empty() ? -1
                                             : std::clamp(dd.selectedIndex >= 0 ? dd.selectedIndex : 0, 0,
                                                          static_cast<int>(dd.options.size()) - 1);
    if (registry_->IsAlive(dd.menuEntity) && registry_->HasComponent<UIOverlayPortalComponent>(dd.menuEntity)) {
      registry_->GetComponent<UIOverlayPortalComponent>(dd.menuEntity).active = true;
    }
    SyncDropdownHighlightFocus(dd);
  }

  void CloseDropdown(const Entity dropdownEntity, const bool restoreFocus = true) {
    if (!registry_ || !registry_->IsAlive(dropdownEntity) ||
        !registry_->HasComponent<UIDropdownComponent>(dropdownEntity)) {
      return;
    }
    auto& dd = registry_->GetComponent<UIDropdownComponent>(dropdownEntity);
    dd.isOpen = false;
    if (registry_->IsAlive(dd.menuEntity) && registry_->HasComponent<UIOverlayPortalComponent>(dd.menuEntity)) {
      registry_->GetComponent<UIOverlayPortalComponent>(dd.menuEntity).active = false;
    }
    if (restoreFocus && registry_->HasComponent<UIFocusComponent>(dropdownEntity)) {
      SetFocus(dropdownEntity, false);
    }
  }

  void CloseAllDropdowns(const bool restoreFocus = false) {
    if (!registry_) return;
    if (!dropdownQuery_) dropdownQuery_ = registry_->CreateQuery<UIDropdownComponent>();
    if (!dropdownQuery_) return;
    dropdownQuery_->Update();
    std::vector<Entity> openIds;
    dropdownQuery_->ForEach([&](const Entity entity, const UIDropdownComponent& dd) {
      if (dd.isOpen) openIds.push_back(entity);
    });
    for (const Entity entity : openIds) {
      CloseDropdown(entity, restoreFocus);
    }
  }

  void SelectDropdownOption(const Entity dropdownEntity, const int index) {
    if (!registry_ || !registry_->IsAlive(dropdownEntity) ||
        !registry_->HasComponent<UIDropdownComponent>(dropdownEntity)) {
      return;
    }
    auto& dd = registry_->GetComponent<UIDropdownComponent>(dropdownEntity);
    if (index < 0 || static_cast<std::size_t>(index) >= dd.options.size()) return;
    dd.selectedIndex = index;
    dd.highlightedIndex = index;
    const std::string selectedVal = dd.options[static_cast<std::size_t>(index)].value;
    const std::string selectedLbl = dd.options[static_cast<std::size_t>(index)].label;
    for (std::size_t i = 0; i < dd.options.size(); ++i) {
      const Entity itemEnt = dd.options[i].itemEntity;
      if (registry_->IsAlive(itemEnt) && registry_->HasComponent<UIFocusComponent>(itemEnt)) {
        registry_->GetComponent<UIFocusComponent>(itemEnt).isChecked = (static_cast<int>(i) == index);
      }
    }
    if (registry_->IsAlive(dd.labelEntity) && registry_->HasComponent<TextLabelComponent>(dd.labelEntity)) {
      registry_->GetComponent<TextLabelComponent>(dd.labelEntity).text = selectedLbl;
    }
    sol::protected_function cb = dd.onSelectCallback;
    CloseDropdown(dropdownEntity, true);
    if (cb.valid() && cb != sol::lua_nil) {
      auto res = cb(index, selectedVal);
      if (!res.valid()) {
        const sol::error err = res;
        Logger::ErrorLua(std::string("UI dropdown on-select: ") + err.what());
      }
    }
  }

  void TickWidgets(const float dt) {
    TickTooltips(dt);
    TickTextInputState(dt);
  }

  void TickTooltips(const float dt) {
    if (!registry_) return;
    if (!tooltipQuery_) tooltipQuery_ = registry_->CreateQuery<UITooltipComponent>();
    if (!tooltipQuery_) return;
    tooltipQuery_->Update();
    bool computedBlockingLayer = false;
    int blockingLayer = std::numeric_limits<int>::min();
    tooltipQuery_->ForEach([&](const Entity entity, UITooltipComponent& tooltip) {
      if (!computedBlockingLayer) {
        computedBlockingLayer = true;
        if (hasMousePos_) {
          blockingLayer = FindTopPointerBlockingLayer(lastMousePos_);
        }
      }
      UpdateSingleTooltip(entity, tooltip, dt, blockingLayer);
    });
  }

  void OnTextInput(const TextInputEvent& event) {
    if (!HasActiveTextInput() || event.text.empty()) return;
    auto& ti = registry_->GetComponent<UITextInputComponent>(activeTextInput_);
    if (ti.isReadOnly) return;
    ti.compositionText.clear();
    ti.compositionStart = 0;
    ti.compositionLength = 0;
    if (InsertTextIntoInput(ti, SanitizeSingleLineUtf8(event.text))) {
      RefreshTextInputDisplay(activeTextInput_, ti);
      UpdatePlatformTextInputArea(activeTextInput_);
      NotifyTextInputChanged(ti);
    }
  }

  void OnTextEditing(const TextEditingEvent& event) {
    if (!HasActiveTextInput()) return;
    auto& ti = registry_->GetComponent<UITextInputComponent>(activeTextInput_);
    if (ti.isReadOnly) return;
    ti.compositionText = event.text;
    ti.compositionStart = event.start;
    ti.compositionLength = event.length;
    RefreshTextInputDisplay(activeTextInput_, ti);
    UpdatePlatformTextInputArea(activeTextInput_);
  }

  bool HandleTextInputKey(const KeyInputEvent& event) {
    if (!HasActiveTextInput()) return false;
    if (!event.isPressed) return true;
    const Entity target = activeTextInput_;
    auto& ti = registry_->GetComponent<UITextInputComponent>(target);
    ti.caretBlinkTimer = 0.0f;

    if (event.inputKey == SDLK_ESCAPE) {
      BlurTextInput();
      return true;
    }
    if (event.inputKey == SDLK_RETURN || event.inputKey == SDLK_KP_ENTER) {
      sol::protected_function submitCb = ti.onSubmitCallback;
      const std::string submitted = ti.value;
      if (submitCb.valid() && submitCb != sol::lua_nil) {
        auto res = submitCb(submitted);
        if (!res.valid()) {
          const sol::error err = res;
          Logger::ErrorLua(std::string("UI text input on-submit: ") + err.what());
        }
      }
      return true;
    }
    if (event.inputKey == SDLK_TAB) {
      BlurTextInput();
      CycleFocusTab((event.inputModifier & SDL_KMOD_SHIFT) != 0);
      return true;
    }

    const bool hasCmdOrCtrl = (event.inputModifier & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
    if (hasCmdOrCtrl && HandleTextInputClipboardShortcut(target, ti, event.inputKey)) {
      return true;
    }
    if (HandleTextInputEditKey(target, ti, event.inputKey, (event.inputModifier & SDL_KMOD_SHIFT) != 0)) {
      return true;
    }
    // Consume all other keys while a TextInput is focused so gameplay shortcuts (WASD/Space) never fire.
    return true;
  }

  void OnWindowLifecycle(const WindowLifecycleEvent& event) {
    if (event.reason == WindowLifecycleEvent::Reason::FocusLost ||
        event.reason == WindowLifecycleEvent::Reason::Minimized ||
        event.reason == WindowLifecycleEvent::Reason::OverlayOpened) {
      OnWindowFocusLost();
    }
  }

  void OnMouseInput(const MouseInputEvent& event) {
    const auto mousePos = GetTransformedMousePos(event);
    if (!mousePos || !EnsureMouseQuery()) {
      return;
    }
    lastMousePos_ = *mousePos;
    hasMousePos_ = true;

    const auto* cameraComp = registry_->TryGet<CameraComponent>();
    const octarine::Rect camera = cameraComp ? cameraComp->viewport : octarine::Rect{};
    const float zoom = (cameraComp && cameraComp->zoom > 0.001f) ? cameraComp->zoom : 1.0f;

    if (event.event.type == SDL_EVENT_MOUSE_MOTION) {
      focusTooltipEligible_ = false;
      UpdateMouseHover(camera, zoom, *mousePos);
      return;
    }
    if (event.event.type == SDL_EVENT_MOUSE_BUTTON_UP && event.event.button == 1) {
      ClearPressedState();
      return;
    }
    if (event.event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && event.event.button == 1) {
      HandleMousePress(camera, zoom, *mousePos);
    }
  }

  void OnMouseWheel(const MouseWheelEvent& event) {
    if (!registry_) return;
    const auto* viewport = registry_->TryGet<ViewportInfo>();
    if (viewport && !viewport->isHovered) return;
    if (!scrollQuery_) {
      scrollQuery_ = registry_->CreateQuery<UIRectComponent, UIScrollComponent>();
    }
    scrollQuery_->Update();

    const int blockingLayer = FindTopPointerBlockingLayer(lastMousePos_);
    Entity bestEntity{static_cast<EcsId>(-1)};
    int bestLayer = std::numeric_limits<int>::min();
    scrollQuery_->ForEach([&](const Entity entity, const UIRectComponent& rect, UIScrollComponent& /*scroll*/) {
      if (!rect.visible || rect.layer < blockingLayer || !ContainsPointInRect(rect, lastMousePos_)) return;
      if (rect.layer >= bestLayer) {
        bestLayer = rect.layer;
        bestEntity = entity;
      }
    });
    if (bestEntity.GetId() != static_cast<std::uint32_t>(-1) && registry_->IsAlive(bestEntity)) {
      auto& scroll = registry_->GetComponent<UIScrollComponent>(bestEntity);
      const auto& rect = registry_->GetComponent<UIRectComponent>(bestEntity);
      const float step = scroll.wheelStep * octarine::ui::ResolveUiScale(registry_);
      if (scroll.scrollVertical) scroll.scrollY -= event.dy * step;
      if (scroll.scrollHorizontal) scroll.scrollX -= event.dx * step;
      scroll.ClampToViewport(rect.Width(), rect.Height());
    }
  }

  [[nodiscard]] bool HasViewportFocus() const {
    if (!registry_) return false;
    const auto* viewport = registry_->TryGet<ViewportInfo>();
    return !viewport || viewport->isFocused;
  }

  template <typename Pred>
  size_t TriggerMatchingButtons(Pred&& matches) {
    if (!buttonQuery_) buttonQuery_ = registry_->CreateQuery<UIButtonComponent>();
    if (!buttonQuery_) return 0;
    buttonQuery_->Update();

    std::vector<Entity> matchedEntities;
    buttonQuery_->ForEach([&](Entity entity, UIButtonComponent& button) {
      if (button.isActive && IsButtonVisible(entity) && matches(button)) {
        matchedEntities.push_back(entity);
      }
    });
    for (const Entity entity : matchedEntities) {
      if (registry_->IsAlive(entity) && registry_->HasComponent<UIButtonComponent>(entity)) {
        TriggerButton(entity, registry_->GetComponent<UIButtonComponent>(entity));
      }
    }
    return matchedEntities.size();
  }

  void OnKeyInput(const KeyInputEvent& event) {
    if (!event.isPressed || !HasViewportFocus()) return;
    if (HasActiveTextInput()) {
      HandleTextInputKey(event);
      return;
    }
    auto* inputSystem = registry_->TryGet<InputSystem>();
    if (inputSystem && inputSystem->IsRebindBlockingInput()) return;
    if (HandleOpenDropdownKey(event.inputKey, event.inputModifier)) return;
    if (HandleFocusKeyNavigation(event.inputKey, event.inputModifier)) return;

    const SDL_Scancode sc = InputSystem::ResolveEventScancode(event);
    const std::string key = InputSystem::ScancodeToCanonicalName(sc);
    if (key.empty()) return;

    TriggerMatchingButtons([&](const UIButtonComponent& button) {
      return MatchesKeyString(button.key, key, inputSystem) || MatchesActionKey(button.action, key, inputSystem);
    });
  }

  void OnGamepadButton(const GamepadButtonEvent& event) {
    if (!event.isPressed || !HasViewportFocus()) return;
    auto* inputSystem = registry_->TryGet<InputSystem>();
    if (inputSystem && inputSystem->IsRebindBlockingInput()) return;
    if (HandleOpenDropdownGamepad(event.button)) return;
    if (HandleFocusGamepadNavigation(event.button)) return;

    const std::string& buttonName = event.buttonName;
    if (buttonName.empty()) return;

    const size_t triggered = TriggerMatchingButtons([&](const UIButtonComponent& button) {
      return MatchesGamepadString(button.controllerButton, buttonName, inputSystem) ||
             MatchesActionGamepad(button.action, buttonName, inputSystem);
    });
    if (triggered == 0 && event.button == SDL_GAMEPAD_BUTTON_SOUTH && EnsureFocusQuery() && HasAnyFocusable() &&
        GetFocusedEntity().GetId() == static_cast<std::uint32_t>(-1)) {
      CycleFocusTab(false);
    }
  }

  void OnGamepadConnected() {
    if (!registry_ || !EnsureFocusQuery() || !HasAnyFocusable()) return;
    if (GetFocusedEntity().GetId() == static_cast<std::uint32_t>(-1)) {
      CycleFocusTab(false);
    }
  }

  void TriggerButton(Entity entity, UIButtonComponent& button) {
    if (!button.isActive) return;

    EmitButtonSound(button.clickSound);
    if (button.clickFunction != sol::lua_nil) {
      sol::protected_function clickFn = button.clickFunction;
      sol::object btnTable = button.buttonTable ? sol::object(*button.buttonTable) : sol::object(sol::lua_nil);
      auto result = clickFn(btnTable, entity);
      if (!result.valid()) {
        const sol::error err = result;
        Logger::ErrorLua(std::string(err.what()));
      }
    }
  }

  void SetFocus(const Entity target, const bool fireFocusCallback = true) {
    if (!EnsureFocusQuery()) return;
    focusTooltipEligible_ = fireFocusCallback;
    const Entity prevFocused = GetFocusedEntity();
    focusQuery_->ForEach([&](const Entity entity, UIFocusComponent& focus) {
      focus.isFocused = (entity == target && focus.isFocusable && !focus.isDisabled && !focus.isInert);
    });
    SyncTextInputFocusTransition(prevFocused, target);
    if (target == prevFocused || !registry_ || !registry_->IsAlive(target) ||
        !registry_->HasComponent<UIFocusComponent>(target) ||
        !registry_->GetComponent<UIFocusComponent>(target).isFocused) {
      return;
    }
    if (registry_->HasComponent<UIButtonComponent>(target)) {
      const auto& btn = registry_->GetComponent<UIButtonComponent>(target);
      EmitButtonSound(btn.focusSound);
      if (fireFocusCallback && btn.focusFunction != sol::lua_nil) {
        const sol::protected_function focusFn = btn.focusFunction;
        const sol::object btnTable = btn.buttonTable ? sol::object(*btn.buttonTable) : sol::object(sol::lua_nil);
        auto result = focusFn(btnTable, target);
        if (!result.valid()) {
          const sol::error err = result;
          Logger::ErrorLua(std::string(err.what()));
        }
      }
    }
    if (registry_->IsAlive(target)) {
      ScrollFocusedIntoView(target);
    }
  }

  [[nodiscard]] Entity GetFocusedEntity() {
    if (!EnsureFocusQuery()) return Entity(static_cast<EcsId>(-1));
    Entity current{static_cast<EcsId>(-1)};
    focusQuery_->ForEach([&](const Entity entity, const UIFocusComponent& focus) {
      if (focus.isFocused && focus.isFocusable && !focus.isDisabled && !focus.isInert && IsButtonVisible(entity)) {
        current = entity;
      }
    });
    return current;
  }

  [[nodiscard]] static Entity ResolveExplicitDirectionTarget(const UIFocusComponent& curFocus,
                                                             const glm::vec2 dir) noexcept {
    if (dir.y < -0.5f) return curFocus.navUp;
    if (dir.y > 0.5f) return curFocus.navDown;
    if (dir.x < -0.5f) return curFocus.navLeft;
    if (dir.x > 0.5f) return curFocus.navRight;
    return Entity{static_cast<EcsId>(-1)};
  }

  bool NavigateDirection(const glm::vec2 dir) {
    if (!EnsureFocusQuery()) return false;
    const Entity current = GetFocusedEntity();
    if (current.GetId() == static_cast<std::uint32_t>(-1)) {
      return CycleFocusTab(false);
    }

    const Entity explicitNext = ResolveExplicitDirectionTarget(registry_->GetComponent<UIFocusComponent>(current), dir);
    if (IsFocusableCandidate(explicitNext)) {
      SetFocus(explicitNext);
      return true;
    }

    if (!registry_->HasComponent<UIRectComponent>(current)) return false;
    const glm::vec2 curCenter = registry_->GetComponent<UIRectComponent>(current).Center();

    Entity best{static_cast<EcsId>(-1)};
    float bestScore = std::numeric_limits<float>::max();
    focusQuery_->ForEach([&](const Entity candidate, const UIFocusComponent& foc) {
      if (candidate == current || !foc.isFocusable || foc.isDisabled || foc.isInert || !IsButtonVisible(candidate)) {
        return;
      }
      if (!registry_->HasComponent<UIRectComponent>(candidate)) return;
      const glm::vec2 delta = registry_->GetComponent<UIRectComponent>(candidate).Center() - curCenter;
      const float proj = delta.x * dir.x + delta.y * dir.y;
      if (proj <= 1.0f) return;
      const float perp = std::abs(delta.x * dir.y - delta.y * dir.x);
      const float score = proj + perp * 2.5f;
      if (score < bestScore) {
        bestScore = score;
        best = candidate;
      }
    });

    if (best.GetId() != static_cast<std::uint32_t>(-1)) {
      SetFocus(best);
      return true;
    }
    return false;
  }

  bool CycleFocusTab(const bool reverse) {
    if (!EnsureFocusQuery()) return false;
    std::vector<std::pair<std::int32_t, Entity>> candidates;
    focusQuery_->ForEach([&](const Entity entity, const UIFocusComponent& foc) {
      if (foc.isFocusable && !foc.isDisabled && !foc.isInert && IsButtonVisible(entity)) {
        candidates.emplace_back(foc.tabIndex, entity);
      }
    });
    if (candidates.empty()) return false;
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });

    const Entity current = GetFocusedEntity();
    size_t nextIdx = 0;
    for (size_t i = 0; i < candidates.size(); ++i) {
      if (candidates[i].second == current) {
        nextIdx = reverse ? ((i + candidates.size() - 1) % candidates.size()) : ((i + 1) % candidates.size());
        break;
      }
    }
    SetFocus(candidates[nextIdx].second);
    return true;
  }

  void TickAnalogNavigation(const float dt) {
    if (!registry_ || !EnsureFocusQuery() || !HasAnyFocusable()) return;
    const auto* viewport = registry_->TryGet<ViewportInfo>();
    if (viewport && !viewport->isFocused) return;
    const auto* inputSystem = registry_->TryGet<InputSystem>();
    if (!inputSystem || inputSystem->IsRebindBlockingInput()) return;

    HandleAnalogLeftStickNav(dt, inputSystem->GamepadStick("left", 0.35f));
    HandleAnalogRightStickScroll(dt, inputSystem->GamepadStick("right", 0.20f));
  }

 private:
  [[nodiscard]] bool IsButtonVisible(const Entity entity) const {
    if (!registry_ || !registry_->IsAlive(entity)) return false;
    if (registry_->HasComponent<UIRectComponent>(entity)) {
      return registry_->GetComponent<UIRectComponent>(entity).visible;
    }
    return true;
  }

  [[nodiscard]] bool IsFocusableCandidate(const Entity entity) const {
    if (entity.GetId() == static_cast<std::uint32_t>(-1) || !IsButtonVisible(entity) ||
        !registry_->HasComponent<UIFocusComponent>(entity)) {
      return false;
    }
    const auto& foc = registry_->GetComponent<UIFocusComponent>(entity);
    return foc.isFocusable && !foc.isDisabled && !foc.isInert;
  }

  [[nodiscard]] int ComputeEntitySortLayer(const Entity entity) const {
    if (registry_ && registry_->HasComponent<UIRectComponent>(entity)) {
      return registry_->GetComponent<UIRectComponent>(entity).layer;
    }
    return 0;
  }

  [[nodiscard]] int FindTopPointerBlockingLayer(const glm::vec2 mousePos) {
    if (!registry_) return std::numeric_limits<int>::min();
    if (!pointerBlockQuery_) {
      pointerBlockQuery_ = registry_->CreateQuery<UIRectComponent>();
    }
    if (!pointerBlockQuery_) return std::numeric_limits<int>::min();
    pointerBlockQuery_->Update();
    int blockingLayer = std::numeric_limits<int>::min();
    pointerBlockQuery_->ForEach([&](const Entity /*entity*/, const UIRectComponent& rect) {
      if (!rect.visible || !rect.blocksPointer || rect.layer <= blockingLayer) return;
      if (!ContainsPointInRect(rect, mousePos) || !IsInsideActiveClip(rect, mousePos)) return;
      blockingLayer = rect.layer;
    });
    return blockingLayer;
  }

  [[nodiscard]] Entity FindTopmostHit(const octarine::Rect& camera, const float zoom, const glm::vec2 mousePos) {
    const int blockingLayer = FindTopPointerBlockingLayer(mousePos);
    Entity topEntity{static_cast<EcsId>(-1)};
    int topLayer = std::numeric_limits<int>::min();
    mouseQuery_->ForEach([&](const Entity entity, UIButtonComponent& button, const GlobalTransformComponent* transform,
                             const BoxColliderComponent* collider) {
      if (!button.isActive || !IsButtonVisible(entity)) return;
      const int layer = ComputeEntitySortLayer(entity);
      if (layer < blockingLayer) return;
      if (!HitTest(entity, button, transform, collider, camera, zoom, mousePos.x, mousePos.y)) return;
      if (layer >= topLayer) {
        topLayer = layer;
        topEntity = entity;
      }
    });
    return topEntity;
  }

  void EmitButtonSound(const std::string& clipId) const {
    if (!event_bus_ || clipId.empty()) return;
    event_bus_->EmitEvent<AudioPlayEvent>(clipId, 1.0f, true, 1.0f, "ui");
  }

  void UpdateMouseHover(const octarine::Rect& camera, const float zoom, const glm::vec2 mousePos) {
    const Entity topHit = FindTopmostHit(camera, zoom, mousePos);
    mouseQuery_->ForEach([&](const Entity entity, UIButtonComponent& button,
                             const GlobalTransformComponent* /*transform*/, const BoxColliderComponent* /*collider*/) {
      if (!button.isActive || !IsButtonVisible(entity)) {
        button.isHovered = false;
        button.isPressed = false;
        return;
      }
      const bool wasHovered = button.isHovered;
      const bool hit = (entity == topHit);
      button.isHovered = hit;
      if (!wasHovered && hit) {
        EmitButtonSound(button.hoverSound);
      }
      if (!hit) button.isPressed = false;
    });
  }

  void ClearPressedState() {
    mouseQuery_->ForEach([&](Entity /*entity*/, UIButtonComponent& button,
                             const GlobalTransformComponent* /*transform*/,
                             const BoxColliderComponent* /*collider*/) { button.isPressed = false; });
  }

  void HandleMousePress(const octarine::Rect& camera, const float zoom, const glm::vec2 mousePos) {
    const Entity topHit = FindTopmostHit(camera, zoom, mousePos);
    const Entity openDd = FindOpenDropdown();
    if (openDd.GetId() != static_cast<std::uint32_t>(-1) && !IsEntityInsideDropdown(topHit, openDd)) {
      CloseDropdown(openDd, false);
    }
    if (HasActiveTextInput() && topHit != activeTextInput_) {
      BlurTextInput();
    }
    if (topHit.GetId() == static_cast<std::uint32_t>(-1) || !registry_->IsAlive(topHit)) return;
    if (registry_->HasComponent<UIFocusComponent>(topHit)) {
      // Suppress on-focus on mouse clicks so first-click inspection runs before focus state flips.
      SetFocus(topHit, false);
    }
    if (!registry_->IsAlive(topHit) || !registry_->HasComponent<UIButtonComponent>(topHit)) return;
    auto& button = registry_->GetComponent<UIButtonComponent>(topHit);
    button.isHovered = true;
    button.isPressed = true;
    TriggerButton(topHit, button);
  }

  void ScrollFocusedIntoView(const Entity target) {
    if (!registry_ || !registry_->HasComponent<UIRectComponent>(target)) return;
    const UIRectComponent& targetRect = registry_->GetComponent<UIRectComponent>(target);
    if (targetRect.Width() <= 0.0f || targetRect.Height() <= 0.0f) return;

    for (auto anc = registry_->GetParent(target); anc.has_value(); anc = registry_->GetParent(*anc)) {
      if (!registry_->IsAlive(*anc) || !registry_->HasComponent<UIScrollComponent>(*anc) ||
          !registry_->HasComponent<UIRectComponent>(*anc)) {
        continue;
      }
      const auto& viewRect = registry_->GetComponent<UIRectComponent>(*anc);
      if (viewRect.Width() <= 0.0f || viewRect.Height() <= 0.0f) continue;
      auto& scroll = registry_->GetComponent<UIScrollComponent>(*anc);
      if (scroll.scrollVertical) {
        if (targetRect.top < viewRect.top) scroll.scrollY -= (viewRect.top - targetRect.top);
        if (targetRect.bottom > viewRect.bottom) scroll.scrollY += (targetRect.bottom - viewRect.bottom);
      }
      if (scroll.scrollHorizontal) {
        if (targetRect.left < viewRect.left) scroll.scrollX -= (viewRect.left - targetRect.left);
        if (targetRect.right > viewRect.right) scroll.scrollX += (targetRect.right - viewRect.right);
      }
      scroll.ClampToViewport(viewRect.Width(), viewRect.Height());
    }
  }

  bool AdjustFocusedSlider(const float dir) {
    const Entity focused = GetFocusedEntity();
    if (focused.GetId() == static_cast<std::uint32_t>(-1) || !registry_->HasComponent<UIButtonComponent>(focused)) {
      return false;
    }
    auto& btn = registry_->GetComponent<UIButtonComponent>(focused);
    if (!btn.isActive || btn.stepFunction == sol::lua_nil) {
      return false;
    }
    auto res = btn.stepFunction(dir);
    if (!res.valid()) {
      const sol::error err = res;
      Logger::ErrorLua(std::string(err.what()));
    }
    EmitButtonSound(btn.clickSound);
    return true;
  }

  void DispatchAnalogDirection(const glm::ivec2 dir) {
    const Entity openDd = FindOpenDropdown();
    if (openDd.GetId() != static_cast<std::uint32_t>(-1)) {
      if (dir.y != 0) MoveDropdownHighlight(openDd, dir.y);
      return;
    }
    if (dir.x != 0 && AdjustFocusedSlider(static_cast<float>(dir.x))) {
      return;
    }
    NavigateDirection(glm::vec2(static_cast<float>(dir.x), static_cast<float>(dir.y)));
  }

  void HandleAnalogLeftStickNav(const float dt, const glm::vec2 stick) {
    glm::ivec2 dir{0, 0};
    if (glm::length(stick) > 0.0f) {
      if (std::abs(stick.x) >= std::abs(stick.y)) {
        dir.x = (stick.x > 0.0f) ? 1 : -1;
      } else {
        dir.y = (stick.y > 0.0f) ? 1 : -1;
      }
    }
    if (dir == glm::ivec2{0, 0}) {
      analogNavDir_ = {0, 0};
      analogNavTimer_ = 0.0f;
      return;
    }
    constexpr float kInitialRepeatDelay = 0.32f;
    constexpr float kRepeatInterval = 0.14f;
    if (dir != analogNavDir_) {
      analogNavDir_ = dir;
      analogNavTimer_ = kInitialRepeatDelay;
      DispatchAnalogDirection(dir);
      return;
    }
    analogNavTimer_ -= dt;
    if (analogNavTimer_ <= 0.0f) {
      analogNavTimer_ = kRepeatInterval;
      DispatchAnalogDirection(dir);
    }
  }

  [[nodiscard]] bool IsScrollTargetInteractive(const Entity entity, const UIRectComponent& rect) {
    if (!rect.visible) return false;
    if (registry_->HasComponent<UIFocusComponent>(entity) &&
        registry_->GetComponent<UIFocusComponent>(entity).isInert) {
      return false;
    }
    return rect.layer >= FindTopPointerBlockingLayer(rect.Center());
  }

  [[nodiscard]] Entity FindActiveScrollEntity() {
    const Entity focused = GetFocusedEntity();
    if (focused.GetId() != static_cast<std::uint32_t>(-1)) {
      for (auto anc = registry_->GetParent(focused); anc.has_value(); anc = registry_->GetParent(*anc)) {
        if (registry_->IsAlive(*anc) && registry_->HasComponent<UIScrollComponent>(*anc) &&
            registry_->HasComponent<UIRectComponent>(*anc) &&
            IsScrollTargetInteractive(*anc, registry_->GetComponent<UIRectComponent>(*anc))) {
          return *anc;
        }
      }
    }
    if (!scrollQuery_) {
      scrollQuery_ = registry_->CreateQuery<UIRectComponent, UIScrollComponent>();
    }
    if (!scrollQuery_) return Entity{static_cast<EcsId>(-1)};
    scrollQuery_->Update();

    Entity bestEntity{static_cast<EcsId>(-1)};
    int bestLayer = std::numeric_limits<int>::min();
    scrollQuery_->ForEach([&](const Entity entity, const UIRectComponent& rect, const UIScrollComponent&) {
      if (IsScrollTargetInteractive(entity, rect) && rect.layer >= bestLayer) {
        bestLayer = rect.layer;
        bestEntity = entity;
      }
    });
    return bestEntity;
  }

  void HandleAnalogRightStickScroll(const float dt, const glm::vec2 stick) {
    if (std::abs(stick.x) <= 0.0f && std::abs(stick.y) <= 0.0f) return;
    const Entity bestEntity = FindActiveScrollEntity();
    if (bestEntity.GetId() == static_cast<std::uint32_t>(-1) || !registry_->IsAlive(bestEntity)) return;

    auto& scroll = registry_->GetComponent<UIScrollComponent>(bestEntity);
    const auto& rect = registry_->GetComponent<UIRectComponent>(bestEntity);
    constexpr float kStickScrollSpeed = 480.0f;
    const float stickSpeed = kStickScrollSpeed * octarine::ui::ResolveUiScale(registry_);
    if (scroll.scrollVertical) scroll.scrollY += stick.y * stickSpeed * dt;
    if (scroll.scrollHorizontal) scroll.scrollX += stick.x * stickSpeed * dt;
    scroll.ClampToViewport(rect.Width(), rect.Height());
  }

  bool TriggerFocusedButton() {
    const Entity focused = GetFocusedEntity();
    if (focused.GetId() == static_cast<std::uint32_t>(-1) || !registry_->HasComponent<UIButtonComponent>(focused)) {
      return false;
    }
    auto& btn = registry_->GetComponent<UIButtonComponent>(focused);
    if (!btn.isActive) return false;
    TriggerButton(focused, btn);
    return true;
  }

  bool HandleFocusKeyNavigation(const SDL_Keycode keycode, const SDL_Keymod mod) {
    if (!EnsureFocusQuery() || !HasAnyFocusable()) return false;
    if (keycode == SDLK_TAB) return CycleFocusTab((mod & SDL_KMOD_SHIFT) != 0);
    if (keycode == SDLK_UP) return NavigateDirection({0.0f, -1.0f});
    if (keycode == SDLK_DOWN) return NavigateDirection({0.0f, 1.0f});
    if (keycode == SDLK_LEFT) return AdjustFocusedSlider(-1.0f) || NavigateDirection({-1.0f, 0.0f});
    if (keycode == SDLK_RIGHT) return AdjustFocusedSlider(1.0f) || NavigateDirection({1.0f, 0.0f});
    if (keycode == SDLK_RETURN || keycode == SDLK_KP_ENTER) {
      return TriggerFocusedButton();
    }
    return false;
  }

  bool HandleFocusGamepadNavigation(const SDL_GamepadButton btn) {
    if (!EnsureFocusQuery() || !HasAnyFocusable()) return false;
    if (btn == SDL_GAMEPAD_BUTTON_DPAD_UP) return NavigateDirection({0.0f, -1.0f});
    if (btn == SDL_GAMEPAD_BUTTON_DPAD_DOWN) return NavigateDirection({0.0f, 1.0f});
    if (btn == SDL_GAMEPAD_BUTTON_DPAD_LEFT) return AdjustFocusedSlider(-1.0f) || NavigateDirection({-1.0f, 0.0f});
    if (btn == SDL_GAMEPAD_BUTTON_DPAD_RIGHT) return AdjustFocusedSlider(1.0f) || NavigateDirection({1.0f, 0.0f});
    if (btn == SDL_GAMEPAD_BUTTON_SOUTH) {
      return TriggerFocusedButton();
    }
    return false;
  }

  bool EnsureFocusQuery() {
    if (!focusQuery_ && registry_) {
      focusQuery_ = registry_->CreateQuery<UIFocusComponent>();
    }
    if (!focusQuery_) return false;
    focusQuery_->Update();
    return true;
  }

  [[nodiscard]] bool HasAnyFocusable() const {
    bool any = false;
    if (!focusQuery_) return false;
    focusQuery_->ForEach([&](const Entity e, const UIFocusComponent& f) {
      if (f.isFocusable && !f.isDisabled && !f.isInert && IsButtonVisible(e)) any = true;
    });
    return any;
  }

  [[nodiscard]] std::optional<glm::vec2> GetTransformedMousePos(const MouseInputEvent& event) const {
    if (!registry_) {
      return glm::vec2{event.event.x, event.event.y};
    }
    const auto* viewport = registry_->TryGet<ViewportInfo>();
    if (viewport && !viewport->isHovered) {
      return std::nullopt;
    }
    const auto* config = registry_->TryGet<GameConfig>();
    if (viewport && config) {
      return viewport->TransformCoordinates(event.event.x, event.event.y, config->windowWidth, config->windowHeight);
    }
    return glm::vec2{event.event.x, event.event.y};
  }

  bool EnsureMouseQuery() {
    if (!mouseQuery_ && registry_) {
      mouseQuery_ =
          registry_->CreateQuery<UIButtonComponent, Opt<GlobalTransformComponent>, Opt<BoxColliderComponent>>();
    }
    if (!mouseQuery_) {
      return false;
    }
    mouseQuery_->Update();
    return true;
  }

  template <typename Fn>
  static bool ForEachCommaToken(const std::string& spec, Fn&& fn) {
    if (spec.empty()) return false;
    size_t start = 0;
    while (start < spec.size()) {
      size_t end = spec.find(',', start);
      if (end == std::string::npos) end = spec.size();
      std::string token = spec.substr(start, end - start);
      const size_t first = token.find_first_not_of(" \t\r\n");
      if (first != std::string::npos) {
        const size_t last = token.find_last_not_of(" \t\r\n");
        token = token.substr(first, last - first + 1);
        if (fn(token)) return true;
      }
      start = end + 1;
    }
    return false;
  }

  static bool MatchesKeyString(const std::string& keySpec, const std::string& keyName, const InputSystem* inputSystem) {
    return ForEachCommaToken(keySpec, [&](const std::string& token) {
      if (inputSystem) {
        return inputSystem->MatchesKeyAlias(token, keyName);
      }
      return InputSystem::MakeKey(token) == InputSystem::MakeKey(keyName);
    });
  }

  static bool MatchesGamepadString(const std::string& buttonSpec, const std::string& buttonName,
                                   const InputSystem* inputSystem) {
    return ForEachCommaToken(buttonSpec, [&](const std::string& token) {
      if (inputSystem) {
        return inputSystem->MatchesGamepadAlias(token, buttonName);
      }
      return InputSystem::MakeKey(token) == InputSystem::MakeKey(buttonName);
    });
  }

  static bool MatchesActionKey(const std::string& actionSpec, const std::string& keyName,
                               const InputSystem* inputSystem) {
    if (!inputSystem) return false;
    return ForEachCommaToken(actionSpec,
                             [&](const std::string& token) { return inputSystem->IsActionBoundToKey(token, keyName); });
  }

  static bool MatchesActionGamepad(const std::string& actionSpec, const std::string& buttonName,
                                   const InputSystem* inputSystem) {
    if (!inputSystem) return false;
    return ForEachCommaToken(actionSpec, [&](const std::string& token) {
      return inputSystem->IsActionBoundToGamepadButton(token, buttonName);
    });
  }

  [[nodiscard]] static bool ContainsPointInCircle(const octarine::ui::ResolvedCircle& c, const glm::vec2 pt) {
    if (c.radiusX <= 0.0f || c.radiusY <= 0.0f) return false;
    const float dx = (pt.x - c.center.x) / c.radiusX;
    const float dy = (pt.y - c.center.y) / c.radiusY;
    return (dx * dx + dy * dy) <= 1.0f;
  }

  [[nodiscard]] static bool ContainsPointInCapsule(const octarine::ui::ResolvedCapsule& c, const glm::vec2 pt) {
    if (c.radius < 0.0f) return false;
    return octarine::collision::PointSegmentDistanceSq(pt, c.start, c.end) <= (c.radius * c.radius);
  }

  [[nodiscard]] static bool ContainsPointInTriangle(const octarine::ui::ResolvedTriangle& t, const glm::vec2 pt) {
    return octarine::collision::PointInTriangle(pt, t.p1, t.p2, t.p3);
  }

  [[nodiscard]] static bool ContainsPointInRect(const UIRectComponent& rect, const glm::vec2 pt) {
    return pt.x >= rect.left && pt.x <= rect.right && pt.y >= rect.top && pt.y <= rect.bottom;
  }

  [[nodiscard]] bool IsInsideActiveClip(const UIRectComponent& rect, const glm::vec2 mouse) const {
    if (rect.clipId == 0 || !registry_) return true;
    const auto* rq = registry_->TryGet<RenderQueue>();
    if (!rq) return true;
    const SDL_Rect* clip = rq->GetClipRect(rect.clipId);
    if (!clip) return true;
    return mouse.x >= static_cast<float>(clip->x) && mouse.x <= static_cast<float>(clip->x + clip->w) &&
           mouse.y >= static_cast<float>(clip->y) && mouse.y <= static_cast<float>(clip->y + clip->h);
  }

  [[nodiscard]] static bool HitTestUIRectBoxCollider(const UIRectComponent& rect, const BoxColliderComponent& box,
                                                     const glm::vec2 mouse, const float uiScale = 1.0f) {
    if (box.width <= 0 && box.height <= 0) {
      return ContainsPointInRect(rect, mouse);
    }
    const float x = rect.left + box.offset.x * uiScale;
    const float y = rect.top + box.offset.y * uiScale;
    return mouse.x >= x && mouse.x <= x + static_cast<float>(box.width) * uiScale && mouse.y >= y &&
           mouse.y <= y + static_cast<float>(box.height) * uiScale;
  }

  [[nodiscard]] bool HasAnyCollider(const Entity entity, const BoxColliderComponent* boxCollider) const {
    return boxCollider != nullptr || registry_->HasComponent<CircleColliderComponent>(entity) ||
           registry_->HasComponent<CapsuleColliderComponent>(entity) ||
           registry_->HasComponent<TriangleColliderComponent>(entity);
  }

  [[nodiscard]] bool HitTestUIRectCollider(const Entity entity, const UIRectComponent& rect,
                                           const BoxColliderComponent* boxCollider, const glm::vec2 mouse,
                                           const float uiScale = 1.0f) const {
    if (boxCollider && HitTestUIRectBoxCollider(rect, *boxCollider, mouse, uiScale)) {
      return true;
    }
    if (registry_->HasComponent<CircleColliderComponent>(entity)) {
      const auto& c = registry_->GetComponent<CircleColliderComponent>(entity);
      if (ContainsPointInCircle(octarine::ui::ResolveCircle(rect, c.offset, c.radius, uiScale), mouse)) return true;
    }
    if (registry_->HasComponent<CapsuleColliderComponent>(entity)) {
      const auto& c = registry_->GetComponent<CapsuleColliderComponent>(entity);
      if (ContainsPointInCapsule(octarine::ui::ResolveCapsule(rect, c.start, c.end, c.radius, uiScale), mouse)) {
        return true;
      }
    }
    if (registry_->HasComponent<TriangleColliderComponent>(entity)) {
      const auto& c = registry_->GetComponent<TriangleColliderComponent>(entity);
      if (ContainsPointInTriangle(octarine::ui::ResolveTriangle(rect, c.p1, c.p2, c.p3, uiScale), mouse)) return true;
    }
    return false;
  }

  [[nodiscard]] bool HitTestUIRect(const Entity entity, const UIRectComponent& rect,
                                   const BoxColliderComponent* boxCollider, const glm::vec2 mouse) const {
    if (!rect.visible || !IsInsideActiveClip(rect, mouse)) {
      return false;
    }
    const float uiScale = octarine::ui::ResolveUiScale(registry_);
    if (HasAnyCollider(entity, boxCollider)) {
      return HitTestUIRectCollider(entity, rect, boxCollider, mouse, uiScale);
    }
    if (registry_->HasComponent<CirclePrimitiveComponent>(entity)) {
      const auto& c = registry_->GetComponent<CirclePrimitiveComponent>(entity);
      return ContainsPointInCircle(octarine::ui::ResolveCircle(rect, c.position, c.radius, uiScale), mouse);
    }
    if (registry_->HasComponent<CapsulePrimitiveComponent>(entity)) {
      const auto& c = registry_->GetComponent<CapsulePrimitiveComponent>(entity);
      return ContainsPointInCapsule(octarine::ui::ResolveCapsule(rect, c.start, c.end, c.radius, uiScale), mouse);
    }
    if (registry_->HasComponent<TrianglePrimitiveComponent>(entity)) {
      const auto& c = registry_->GetComponent<TrianglePrimitiveComponent>(entity);
      return ContainsPointInTriangle(octarine::ui::ResolveTriangle(rect, c.p1, c.p2, c.p3, uiScale), mouse);
    }
    return ContainsPointInRect(rect, mouse);
  }

  template <typename ColliderT>
  [[nodiscard]] bool HitTestCollider(const Entity entity, const GlobalTransformComponent& transform,
                                     const glm::vec2 worldMouse) const {
    if (!registry_->HasComponent<ColliderT>(entity)) return false;
    const auto& c = registry_->GetComponent<ColliderT>(entity);
    return KDTreeCollisionSystem::BuildBox(entity, transform, c, EntityMaskComponent{}).containsPoint(worldMouse);
  }

  [[nodiscard]] bool HitTestTransformPrimitive(const Entity entity, const GlobalTransformComponent& transform,
                                               const glm::vec2 worldMouse) const {
    if (registry_->HasComponent<SquarePrimitiveComponent>(entity)) {
      const auto& s = registry_->GetComponent<SquarePrimitiveComponent>(entity);
      const BoxColliderComponent col(static_cast<int>(s.width), static_cast<int>(s.height), s.position, s.isFixed);
      if (KDTreeCollisionSystem::BuildBox(entity, transform, col, EntityMaskComponent{}).containsPoint(worldMouse)) {
        return true;
      }
    }
    if (registry_->HasComponent<CirclePrimitiveComponent>(entity)) {
      const auto& c = registry_->GetComponent<CirclePrimitiveComponent>(entity);
      const CircleColliderComponent col(c.radius, c.position, c.isFixed);
      if (KDTreeCollisionSystem::BuildBox(entity, transform, col, EntityMaskComponent{}).containsPoint(worldMouse)) {
        return true;
      }
    }
    if (registry_->HasComponent<CapsulePrimitiveComponent>(entity)) {
      const auto& c = registry_->GetComponent<CapsulePrimitiveComponent>(entity);
      const CapsuleColliderComponent col(c.start, c.end, c.radius, c.isFixed);
      if (KDTreeCollisionSystem::BuildBox(entity, transform, col, EntityMaskComponent{}).containsPoint(worldMouse)) {
        return true;
      }
    }
    if (registry_->HasComponent<TrianglePrimitiveComponent>(entity)) {
      const auto& t = registry_->GetComponent<TrianglePrimitiveComponent>(entity);
      const TriangleColliderComponent col(t.p1, t.p2, t.p3, t.isFixed);
      if (KDTreeCollisionSystem::BuildBox(entity, transform, col, EntityMaskComponent{}).containsPoint(worldMouse)) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] bool HitTest(const Entity entity, const UIButtonComponent& button,
                             const GlobalTransformComponent* transform, const BoxColliderComponent* collider,
                             const octarine::Rect& camera, const float zoom, const float mouseX,
                             const float mouseY) const {
    if (registry_->HasComponent<UIRectComponent>(entity)) {
      return HitTestUIRect(entity, registry_->GetComponent<UIRectComponent>(entity), collider, {mouseX, mouseY});
    }
    if (!transform) return false;
    const glm::vec2 worldMouse =
        button.isFixed ? glm::vec2{mouseX, mouseY} : glm::vec2{mouseX / zoom + camera.x, mouseY / zoom + camera.y};
    if (HasAnyCollider(entity, collider)) {
      if (collider && KDTreeCollisionSystem::BuildBox(entity, *transform, *collider, EntityMaskComponent{})
                          .containsPoint(worldMouse)) {
        return true;
      }
      return HitTestCollider<CircleColliderComponent>(entity, *transform, worldMouse) ||
             HitTestCollider<CapsuleColliderComponent>(entity, *transform, worldMouse) ||
             HitTestCollider<TriangleColliderComponent>(entity, *transform, worldMouse);
    }
    return HitTestTransformPrimitive(entity, *transform, worldMouse);
  }

  [[nodiscard]] SDL_Window* ResolveSdlWindow() const {
    if (!registry_) return nullptr;
    const auto* ctx = registry_->TryGet<EngineContext>();
    return ctx ? ctx->sdlWindow : nullptr;
  }

  void UpdatePlatformTextInputArea(const Entity entity) const {
    SDL_Window* window = ResolveSdlWindow();
    if (window == nullptr || !registry_ || !registry_->IsAlive(entity) ||
        !registry_->HasComponent<UIRectComponent>(entity)) {
      return;
    }
    const auto& rect = registry_->GetComponent<UIRectComponent>(entity);
    const SDL_Rect area{static_cast<int>(std::floor(rect.left)), static_cast<int>(std::floor(rect.top)),
                        std::max(1, static_cast<int>(std::ceil(rect.Width()))),
                        std::max(1, static_cast<int>(std::ceil(rect.Height())))};
    int cursorPx = 0;
    if (registry_->HasComponent<UITextInputComponent>(entity)) {
      const auto& ti = registry_->GetComponent<UITextInputComponent>(entity);
      const std::size_t cps = octarine::utf8::CountCodepoints(std::string_view(ti.value).substr(0, ti.caretBytePos));
      cursorPx = static_cast<int>(cps) * 8;
    }
    SDL_SetTextInputArea(window, &area, cursorPx);
  }

  void StartPlatformTextInput(const Entity entity) {
    if (SDL_Window* window = ResolveSdlWindow(); window != nullptr) {
      SDL_StartTextInput(window);
      UpdatePlatformTextInputArea(entity);
    }
    if (!platformTextInputActive_) {
      platformTextInputActive_ = true;
      ++textInputStartCount_;
    }
    if (registry_) {
      if (auto* inputSys = registry_->TryGet<InputSystem>()) {
        inputSys->ClearHeldInputs();
      }
    }
  }

  void StopPlatformTextInput() {
    if (!platformTextInputActive_) return;
    if (SDL_Window* window = ResolveSdlWindow(); window != nullptr) {
      SDL_StopTextInput(window);
    }
    platformTextInputActive_ = false;
    ++textInputStopCount_;
  }

  void SyncTextInputFocusTransition(const Entity prevFocused, const Entity target) {
    if (!registry_) return;
    if (prevFocused != target && prevFocused.GetId() != static_cast<std::uint32_t>(-1) &&
        registry_->IsAlive(prevFocused) && registry_->HasComponent<UITextInputComponent>(prevFocused)) {
      auto& prevTi = registry_->GetComponent<UITextInputComponent>(prevFocused);
      prevTi.isFocused = false;
      prevTi.compositionText.clear();
      prevTi.ClearSelection();
      RefreshTextInputDisplay(prevFocused, prevTi);
    }
    const bool targetIsFocusedInput = registry_->IsAlive(target) &&
                                      registry_->HasComponent<UITextInputComponent>(target) &&
                                      registry_->HasComponent<UIFocusComponent>(target) &&
                                      registry_->GetComponent<UIFocusComponent>(target).isFocused;
    if (targetIsFocusedInput) {
      activeTextInput_ = target;
      auto& ti = registry_->GetComponent<UITextInputComponent>(target);
      ti.isFocused = true;
      ti.caretBlinkTimer = 0.0f;
      ti.ClampCaret();
      RefreshTextInputDisplay(target, ti);
      StartPlatformTextInput(target);
    } else if (activeTextInput_.GetId() != static_cast<std::uint32_t>(-1)) {
      activeTextInput_ = Entity{static_cast<EcsId>(-1)};
      StopPlatformTextInput();
    }
  }

  void TickTextInputState(const float dt) {
    if (!registry_ || activeTextInput_.GetId() == static_cast<std::uint32_t>(-1)) return;
    if (!HasActiveTextInput()) {
      BlurTextInput();
      return;
    }
    auto& ti = registry_->GetComponent<UITextInputComponent>(activeTextInput_);
    ti.caretBlinkTimer += dt;
    if (ti.caretBlinkTimer >= 1.0f) {
      ti.caretBlinkTimer = std::fmod(ti.caretBlinkTimer, 1.0f);
    }
  }

  static std::string SanitizeSingleLineUtf8(const std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (const char c : input) {
      if (c != '\r' && c != '\n') out.push_back(c);
    }
    return out;
  }

  static void DeleteSelectionFromInput(UITextInputComponent& ti) {
    if (!ti.HasSelection()) return;
    const auto [selStart, selEnd] = ti.SelectionRange();
    ti.value.erase(selStart, selEnd - selStart);
    ti.caretBytePos = selStart;
    ti.ClearSelection();
  }

  static bool InsertTextIntoInput(UITextInputComponent& ti, std::string insertText) {
    ti.ClampCaret();
    const bool hadSelection = ti.HasSelection();
    if (hadSelection) {
      DeleteSelectionFromInput(ti);
    }
    if (ti.maxLength > 0) {
      const std::size_t currentCps = octarine::utf8::CountCodepoints(ti.value);
      const std::size_t room = (currentCps < ti.maxLength) ? (ti.maxLength - currentCps) : 0;
      insertText = octarine::utf8::TruncateToCodepoints(insertText, room);
    }
    if (insertText.empty()) {
      return hadSelection;
    }
    ti.value.insert(ti.caretBytePos, insertText);
    ti.caretBytePos += insertText.size();
    ti.ClearSelection();
    return true;
  }

  void RefreshTextInputDisplay(const Entity entity, const UITextInputComponent& ti) const {
    if (!registry_) return;
    const Entity lblEnt = (ti.textEntity.GetId() != static_cast<std::uint32_t>(-1) && registry_->IsAlive(ti.textEntity))
                              ? ti.textEntity
                              : entity;
    if (!registry_->IsAlive(lblEnt) || !registry_->HasComponent<TextLabelComponent>(lblEnt)) return;
    auto& lbl = registry_->GetComponent<TextLabelComponent>(lblEnt);
    UITextInputDisplay display = ti.FormatDisplay();
    lbl.text = std::move(display.text);
    lbl.color = display.color;
  }

  void NotifyTextInputChanged(const UITextInputComponent& ti) const {
    if (!ti.onChangeCallback.valid() || ti.onChangeCallback == sol::lua_nil) return;
    sol::protected_function cb = ti.onChangeCallback;
    auto res = cb(ti.value);
    if (!res.valid()) {
      const sol::error err = res;
      Logger::ErrorLua(std::string("UI text input on-change: ") + err.what());
    }
  }

  bool HandleTextInputClipboardShortcut(const Entity target, UITextInputComponent& ti, const SDL_Keycode key) {
    if (key == SDLK_A) {
      ti.selectionAnchorBytePos = 0;
      ti.caretBytePos = ti.value.size();
      return true;
    }
    if (key == SDLK_C) {
      if (ti.HasSelection() && !ti.isPassword) {
        const auto [s, e] = ti.SelectionRange();
        SDL_SetClipboardText(ti.value.substr(s, e - s).c_str());
      }
      return true;
    }
    if (key == SDLK_X) {
      if (ti.HasSelection() && !ti.isPassword) {
        const auto [s, e] = ti.SelectionRange();
        SDL_SetClipboardText(ti.value.substr(s, e - s).c_str());
        if (!ti.isReadOnly) {
          DeleteSelectionFromInput(ti);
          RefreshTextInputDisplay(target, ti);
          NotifyTextInputChanged(ti);
        }
      }
      return true;
    }
    if (key == SDLK_V && !ti.isReadOnly) {
      if (char* clip = SDL_GetClipboardText(); clip != nullptr) {
        const std::string pasted = SanitizeSingleLineUtf8(clip);
        SDL_free(clip);
        if (InsertTextIntoInput(ti, pasted)) {
          RefreshTextInputDisplay(target, ti);
          UpdatePlatformTextInputArea(target);
          NotifyTextInputChanged(ti);
        }
      }
      return true;
    }
    return false;
  }

  bool HandleTextInputEditKey(const Entity target, UITextInputComponent& ti, const SDL_Keycode key, const bool shift) {
    ti.ClampCaret();
    if (key == SDLK_BACKSPACE && !ti.isReadOnly) {
      if (ti.HasSelection()) {
        DeleteSelectionFromInput(ti);
      } else if (ti.caretBytePos > 0) {
        const std::size_t prev = octarine::utf8::PrevCodepointByteOffset(ti.value, ti.caretBytePos);
        ti.value.erase(prev, ti.caretBytePos - prev);
        ti.caretBytePos = prev;
        ti.ClearSelection();
      } else {
        return true;
      }
      RefreshTextInputDisplay(target, ti);
      UpdatePlatformTextInputArea(target);
      NotifyTextInputChanged(ti);
      return true;
    }
    if (key == SDLK_DELETE && !ti.isReadOnly) {
      if (ti.HasSelection()) {
        DeleteSelectionFromInput(ti);
      } else if (ti.caretBytePos < ti.value.size()) {
        const std::size_t next = octarine::utf8::NextCodepointByteOffset(ti.value, ti.caretBytePos);
        ti.value.erase(ti.caretBytePos, next - ti.caretBytePos);
        ti.ClearSelection();
      } else {
        return true;
      }
      RefreshTextInputDisplay(target, ti);
      UpdatePlatformTextInputArea(target);
      NotifyTextInputChanged(ti);
      return true;
    }
    if (key == SDLK_LEFT || key == SDLK_RIGHT || key == SDLK_HOME || key == SDLK_END) {
      if (key == SDLK_LEFT) {
        ti.caretBytePos = (!shift && ti.HasSelection())
                              ? ti.SelectionRange().first
                              : octarine::utf8::PrevCodepointByteOffset(ti.value, ti.caretBytePos);
      } else if (key == SDLK_RIGHT) {
        ti.caretBytePos = (!shift && ti.HasSelection())
                              ? ti.SelectionRange().second
                              : octarine::utf8::NextCodepointByteOffset(ti.value, ti.caretBytePos);
      } else if (key == SDLK_HOME) {
        ti.caretBytePos = 0;
      } else {
        ti.caretBytePos = ti.value.size();
      }
      if (!shift) ti.ClearSelection();
      RefreshTextInputDisplay(target, ti);
      UpdatePlatformTextInputArea(target);
      return true;
    }
    return false;
  }

  [[nodiscard]] Entity FindOpenDropdown() {
    if (!registry_) return Entity{static_cast<EcsId>(-1)};
    if (!dropdownQuery_) dropdownQuery_ = registry_->CreateQuery<UIDropdownComponent>();
    if (!dropdownQuery_) return Entity{static_cast<EcsId>(-1)};
    dropdownQuery_->Update();
    Entity open{static_cast<EcsId>(-1)};
    dropdownQuery_->ForEach([&](const Entity entity, const UIDropdownComponent& dd) {
      if (dd.isOpen) open = entity;
    });
    return open;
  }

  [[nodiscard]] bool IsEntityInsideDropdown(const Entity candidate, const Entity dropdownEntity) const {
    if (candidate.GetId() == static_cast<std::uint32_t>(-1) || !registry_ || !registry_->IsAlive(dropdownEntity)) {
      return false;
    }
    if (candidate == dropdownEntity) return true;
    if (!registry_->HasComponent<UIDropdownComponent>(dropdownEntity)) return false;
    const Entity menuEntity = registry_->GetComponent<UIDropdownComponent>(dropdownEntity).menuEntity;
    if (candidate == menuEntity) return true;
    for (auto anc = registry_->GetParent(candidate); anc.has_value(); anc = registry_->GetParent(*anc)) {
      if (*anc == dropdownEntity || *anc == menuEntity) return true;
    }
    return false;
  }

  void SyncDropdownHighlightFocus(const UIDropdownComponent& dd) {
    if (dd.highlightedIndex < 0 || static_cast<std::size_t>(dd.highlightedIndex) >= dd.options.size()) return;
    const Entity itemEnt = dd.options[static_cast<std::size_t>(dd.highlightedIndex)].itemEntity;
    if (registry_ && registry_->IsAlive(itemEnt) && registry_->HasComponent<UIFocusComponent>(itemEnt)) {
      SetFocus(itemEnt, false);
    }
  }

  void MoveDropdownHighlight(const Entity dropdownEntity, const int delta) {
    if (!registry_ || !registry_->IsAlive(dropdownEntity) ||
        !registry_->HasComponent<UIDropdownComponent>(dropdownEntity)) {
      return;
    }
    auto& dd = registry_->GetComponent<UIDropdownComponent>(dropdownEntity);
    if (dd.options.empty()) return;
    const int maxIdx = static_cast<int>(dd.options.size()) - 1;
    const int base = (dd.highlightedIndex >= 0) ? dd.highlightedIndex : 0;
    dd.highlightedIndex = std::clamp(base + delta, 0, maxIdx);
    SyncDropdownHighlightFocus(dd);
  }

  bool HandleOpenDropdownKey(const SDL_Keycode keycode, const SDL_Keymod mod) {
    const Entity openDd = FindOpenDropdown();
    if (openDd.GetId() == static_cast<std::uint32_t>(-1)) return false;
    auto& dd = registry_->GetComponent<UIDropdownComponent>(openDd);
    if (keycode == SDLK_ESCAPE) {
      CloseDropdown(openDd, true);
      return true;
    }
    if (keycode == SDLK_UP) {
      MoveDropdownHighlight(openDd, -1);
      return true;
    }
    if (keycode == SDLK_DOWN) {
      MoveDropdownHighlight(openDd, 1);
      return true;
    }
    if (keycode == SDLK_HOME && !dd.options.empty()) {
      dd.highlightedIndex = 0;
      SyncDropdownHighlightFocus(dd);
      return true;
    }
    if (keycode == SDLK_END && !dd.options.empty()) {
      dd.highlightedIndex = static_cast<int>(dd.options.size()) - 1;
      SyncDropdownHighlightFocus(dd);
      return true;
    }
    if (keycode == SDLK_RETURN || keycode == SDLK_KP_ENTER || keycode == SDLK_SPACE) {
      if (dd.highlightedIndex >= 0) {
        SelectDropdownOption(openDd, dd.highlightedIndex);
      } else {
        CloseDropdown(openDd, true);
      }
      return true;
    }
    if (keycode == SDLK_TAB) {
      CloseDropdown(openDd, false);
      return CycleFocusTab((mod & SDL_KMOD_SHIFT) != 0);
    }
    return false;
  }

  bool HandleOpenDropdownGamepad(const SDL_GamepadButton btn) {
    const Entity openDd = FindOpenDropdown();
    if (openDd.GetId() == static_cast<std::uint32_t>(-1)) return false;
    auto& dd = registry_->GetComponent<UIDropdownComponent>(openDd);
    if (btn == SDL_GAMEPAD_BUTTON_EAST) {
      CloseDropdown(openDd, true);
      return true;
    }
    if (btn == SDL_GAMEPAD_BUTTON_DPAD_UP) {
      MoveDropdownHighlight(openDd, -1);
      return true;
    }
    if (btn == SDL_GAMEPAD_BUTTON_DPAD_DOWN) {
      MoveDropdownHighlight(openDd, 1);
      return true;
    }
    if (btn == SDL_GAMEPAD_BUTTON_SOUTH) {
      if (dd.highlightedIndex >= 0) {
        SelectDropdownOption(openDd, dd.highlightedIndex);
      } else {
        CloseDropdown(openDd, true);
      }
      return true;
    }
    return false;
  }

  [[nodiscard]] bool IsTooltipTargetHovered(const Entity entity, const int blockingLayer) const {
    if (registry_->HasComponent<UIButtonComponent>(entity) &&
        registry_->GetComponent<UIButtonComponent>(entity).isHovered) {
      return true;
    }
    if (!hasMousePos_ || !registry_->HasComponent<UIRectComponent>(entity)) return false;
    const auto& rect = registry_->GetComponent<UIRectComponent>(entity);
    if (!rect.visible || rect.layer < blockingLayer) return false;
    return ContainsPointInRect(rect, lastMousePos_) && IsInsideActiveClip(rect, lastMousePos_);
  }

  void UpdateSingleTooltip(const Entity entity, UITooltipComponent& tooltip, const float dt,
                           const int blockingLayer) const {
    if (!registry_->IsAlive(tooltip.portalEntity) ||
        !registry_->HasComponent<UIOverlayPortalComponent>(tooltip.portalEntity)) {
      return;
    }
    auto& portal = registry_->GetComponent<UIOverlayPortalComponent>(tooltip.portalEntity);
    if (!IsButtonVisible(entity)) {
      tooltip.hoverTimer = 0.0f;
      tooltip.isVisible = false;
      tooltip.triggeredByFocus = false;
      portal.active = false;
      return;
    }

    const bool focusTriggered = tooltip.showOnFocus && focusTooltipEligible_ &&
                                registry_->HasComponent<UIFocusComponent>(entity) &&
                                registry_->GetComponent<UIFocusComponent>(entity).isFocused &&
                                !registry_->GetComponent<UIFocusComponent>(entity).isDisabled &&
                                !registry_->GetComponent<UIFocusComponent>(entity).isInert;
    if (focusTriggered) {
      tooltip.isVisible = true;
      tooltip.triggeredByFocus = true;
      portal.active = true;
      portal.usePointerAnchor = false;
      return;
    }

    if (IsTooltipTargetHovered(entity, blockingLayer)) {
      tooltip.hoverTimer += dt;
      if (tooltip.hoverTimer >= tooltip.delaySeconds) {
        tooltip.isVisible = true;
        tooltip.triggeredByFocus = false;
        portal.active = true;
        portal.usePointerAnchor = true;
        portal.pointerX = lastMousePos_.x;
        portal.pointerY = lastMousePos_.y;
      }
      return;
    }

    tooltip.hoverTimer = 0.0f;
    tooltip.isVisible = false;
    tooltip.triggeredByFocus = false;
    portal.active = false;
  }

  using MouseQuery = ComponentQuery<UIButtonComponent, Opt<GlobalTransformComponent>, Opt<BoxColliderComponent>>;
  using ButtonQuery = ComponentQuery<UIButtonComponent>;
  using FocusQuery = ComponentQuery<UIFocusComponent>;
  using ScrollQuery = ComponentQuery<UIRectComponent, UIScrollComponent>;
  using PointerBlockQuery = ComponentQuery<UIRectComponent>;
  using TooltipQuery = ComponentQuery<UITooltipComponent>;
  using DropdownQuery = ComponentQuery<UIDropdownComponent>;

  Registry* registry_ = nullptr;
  EventBus* event_bus_ = nullptr;
  std::unique_ptr<MouseQuery> mouseQuery_ = nullptr;
  std::unique_ptr<ButtonQuery> buttonQuery_ = nullptr;
  std::unique_ptr<FocusQuery> focusQuery_ = nullptr;
  std::unique_ptr<ScrollQuery> scrollQuery_ = nullptr;
  std::unique_ptr<PointerBlockQuery> pointerBlockQuery_ = nullptr;
  std::unique_ptr<TooltipQuery> tooltipQuery_ = nullptr;
  std::unique_ptr<DropdownQuery> dropdownQuery_ = nullptr;
  Entity activeTextInput_{static_cast<EcsId>(-1)};
  bool platformTextInputActive_ = false;
  bool hasMousePos_ = false;
  bool focusTooltipEligible_ = false;
  std::uint64_t textInputStartCount_ = 0;
  std::uint64_t textInputStopCount_ = 0;
  glm::vec2 lastMousePos_{0.0f, 0.0f};
  glm::ivec2 analogNavDir_{0, 0};
  float analogNavTimer_ = 0.0f;
  std::vector<EventBus::SubscriptionHandle> subscriptions_{};
};
