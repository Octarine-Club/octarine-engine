#include <SDL3/SDL.h>

#include <cmath>
#include <iostream>
#include <memory>
#include <string>

#include "Components/SpriteComponent.h"
#include "Components/SquarePrimitiveComponent.h"
#include "Components/TextLabelComponent.h"
#include "Components/UIButtonComponent.h"
#include "Components/UICanvasComponent.h"
#include "Components/UIClipComponent.h"
#include "Components/UIDropdownComponent.h"
#include "Components/UIFlexComponent.h"
#include "Components/UIFocusComponent.h"
#include "Components/UILayoutBoxComponent.h"
#include "Components/UIOverlayPortalComponent.h"
#include "Components/UIRectComponent.h"
#include "Components/UIScrollComponent.h"
#include "Components/UITextInputComponent.h"
#include "Components/UITooltipComponent.h"
#include "Components/ViewportInfo.h"
#include "ECS/Registry.h"
#include "EventBus/EventBus.h"
#include "Events/GamepadButtonEvent.h"
#include "Events/KeyInputEvent.h"
#include "Events/MouseInputEvent.h"
#include "Events/TextInputEvent.h"
#include "Events/WindowLifecycleEvent.h"
#include "Game/GameConfig.h"
#include "Renderer/RenderQueue.h"
#include "Systems/InputSystem.h"
#include "Systems/UIButtonSystem.h"
#include "Systems/UILayoutSystem.h"
#include "TestHarness.h"
#include "UI/OxmlContract.h"
#include "UI/OxmlParser.h"
#include "UI/UIRuntime.h"

using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

struct WidgetTestHarness {
  sol::state lua{};
  Registry registry{};
  std::unique_ptr<EventBus> eventBus{std::make_unique<EventBus>()};
  std::unique_ptr<UIRuntime> runtime{};

  explicit WidgetTestHarness(const int w = 800, const int h = 600) {
    lua.open_libraries(sol::lib::base, sol::lib::table, sol::lib::string, sol::lib::math);
    GameConfig cfg{};
    cfg.windowWidth = w;
    cfg.windowHeight = h;
    registry.Set<GameConfig>(cfg);
    registry.Set<RenderQueue>(RenderQueue{});
    ViewportInfo vp{};
    vp.width = static_cast<float>(w);
    vp.height = static_cast<float>(h);
    vp.isHovered = true;
    vp.isFocused = true;
    registry.Set<ViewportInfo>(vp);

    registry.RegisterBulkSystem(UILayoutSystem());

    auto& inputSys = registry.Set<InputSystem>(InputSystem{});
    inputSys.SubscribeToEvents(eventBus, &registry);

    auto& uiButtons = registry.Set<UIButtonSystem>(UIButtonSystem{});
    uiButtons.Init(&registry, eventBus);

    runtime = std::make_unique<UIRuntime>(&lua, &registry, nullptr);
  }

  ~WidgetTestHarness() { registry.ValidateInvariants(); }

  void RunLayout() {
    registry.Get<RenderQueue>().Clear();
    registry.Update(0.016f);
    registry.ValidateInvariants();
  }

  UIButtonSystem& Buttons() { return registry.Get<UIButtonSystem>(); }

  void MoveMouse(const float x, const float y) const {
    SDL_MouseButtonEvent ev{};
    ev.type = SDL_EVENT_MOUSE_MOTION;
    ev.x = x;
    ev.y = y;
    eventBus->EmitEvent<MouseInputEvent>(ev);
  }

  void ClickMouse(const float x, const float y) const {
    SDL_MouseButtonEvent down{};
    down.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    down.button = 1;
    down.down = true;
    down.x = x;
    down.y = y;
    eventBus->EmitEvent<MouseInputEvent>(down);

    SDL_MouseButtonEvent up{};
    up.type = SDL_EVENT_MOUSE_BUTTON_UP;
    up.button = 1;
    up.down = false;
    up.x = x;
    up.y = y;
    eventBus->EmitEvent<MouseInputEvent>(up);
  }

  void PressKey(const SDL_Keycode key, const SDL_Keymod mod = SDL_KMOD_NONE,
                const SDL_Scancode sc = SDL_SCANCODE_UNKNOWN) const {
    eventBus->EmitEvent<KeyInputEvent>(key, mod, true, sc);
  }

  void PressGamepad(const SDL_GamepadButton btn, const std::string& name) const {
    eventBus->EmitEvent<GamepadButtonEvent>(static_cast<SDL_JoystickID>(1), btn, name, true);
  }
};

void TestOxmlContractForNewWidgets() {
  std::cout << "[widgets] OXML contract validation for Tooltip, Dropdown/Select, and TextInput\n";
  const std::string oxml = R"(
<Canvas>
  <Panel>
    <Button text="Save" tooltip="Save progress {slotName}" tooltip-delay="0.35">
      <Tooltip text="Detailed {tipDetail}" delay="0.25" />
    </Button>
    <Dropdown bind-value="settings.quality" on-change="onQualityChange">
      <Option value="low" text="Low" />
      <Option value="high" text="High" />
    </Dropdown>
    <Select bind-value="settings.lang" options="{availableLangs}" on-change="onLangChange" />
    <TextInput placeholder="Name..." max-length="16" bind-value="player.name"
               on-change="onNameChange" on-submit="onNameSubmit" />
  </Panel>
</Canvas>
)";
  const OxmlParseResult parsed = OxmlParser::Parse(oxml);
  Check(parsed.ok, "OXML with Tooltip, Dropdown, Select, TextInput parses cleanly");

  const OxmlContract contract = InspectOxmlContract(parsed.document);
  CheckEq(contract.unsupportedAttrs.size(), static_cast<std::size_t>(0),
          "Zero unsupported attributes for new widgets (including on-submit)");

  bool hasQuality = false;
  bool hasLang = false;
  bool hasLangOpts = false;
  bool hasPlayerName = false;
  bool hasSlotName = false;
  for (const auto& f : contract.fields) {
    if (f.path == "settings.quality") {
      hasQuality = f.isTwoWay && f.sampleHint == "dropdown" && f.radioOptions.size() == 2;
    } else if (f.path == "settings.lang") {
      hasLang = f.isTwoWay && f.sampleHint == "dropdown";
    } else if (f.path == "availableLangs") {
      hasLangOpts = (f.inferredType == ContractFieldType::Array);
    } else if (f.path == "player.name") {
      hasPlayerName = f.isTwoWay && f.sampleHint == "text_input";
    } else if (f.path == "slotName") {
      hasSlotName = true;
    }
  }
  Check(hasQuality, "Dropdown bind-value inferred as two-way dropdown with 2 options");
  Check(hasLang, "Select alias bind-value inferred as two-way dropdown");
  Check(hasLangOpts, "Select options binding inferred as Array");
  Check(hasPlayerName, "TextInput bind-value inferred as two-way text_input");
  Check(hasSlotName, "Tooltip attribute interpolation binding recorded");

  bool hasOnSubmit = false;
  for (const auto& cb : contract.callbacks) {
    if (cb.name == "onNameSubmit" && cb.sourceAttr == "on-submit") hasOnSubmit = true;
  }
  Check(hasOnSubmit, "TextInput on-submit callback recorded in contract");
}

void TestOverlayPortalUnclippedAndClamped() {
  std::cout << "[widgets] Overlay portal renders unclipped above ancestor UIClipComponent and clamps to viewport\n";
  WidgetTestHarness h(800, 600);

  const Entity canvas = h.registry.CreateEntity();
  h.registry.AddComponent(canvas, UICanvasComponent{true, 800.0f, 600.0f, 10});

  const Entity clippedPanel = h.registry.CreateEntity();
  h.registry.SetParent(clippedPanel, canvas);
  UILayoutBoxComponent panelBox;
  panelBox.width = 200.0f;
  panelBox.widthUnit = UIUnit::Px;
  panelBox.height = 100.0f;
  panelBox.heightUnit = UIUnit::Px;
  panelBox.marginLeft = 580.0f;
  panelBox.marginTop = 490.0f;
  h.registry.AddComponent(clippedPanel, panelBox);
  h.registry.AddComponent(clippedPanel, UIClipComponent{});
  h.registry.AddComponent(clippedPanel, UIFlexComponent{FlexDirection::Column});

  const Entity anchorBtn = h.registry.CreateEntity();
  h.registry.SetParent(anchorBtn, clippedPanel);
  UILayoutBoxComponent btnBox;
  btnBox.width = 180.0f;
  btnBox.widthUnit = UIUnit::Px;
  btnBox.height = 40.0f;
  btnBox.heightUnit = UIUnit::Px;
  h.registry.AddComponent(anchorBtn, btnBox);

  const Entity portal = h.registry.CreateEntity();
  h.registry.SetParent(portal, anchorBtn);
  UILayoutBoxComponent portalBox;
  portalBox.width = 260.0f;
  portalBox.widthUnit = UIUnit::Px;
  portalBox.height = 140.0f;
  portalBox.heightUnit = UIUnit::Px;
  h.registry.AddComponent(portal, portalBox);
  UIOverlayPortalComponent portalComp;
  portalComp.anchorEntity = anchorBtn;
  portalComp.anchorMode = UIOverlayAnchorMode::BelowOrAbove;
  portalComp.overlayLayer = UIOverlayPortalComponent::kDefaultDropdownLayer;
  portalComp.active = true;
  h.registry.AddComponent(portal, portalComp);

  h.RunLayout();

  const auto& anchorRect = h.registry.GetComponent<UIRectComponent>(anchorBtn);
  const auto& portalRect = h.registry.GetComponent<UIRectComponent>(portal);
  Check(anchorRect.clipId != 0, "Anchor inside clipped panel inherits non-zero clipId");
  CheckEq(portalRect.clipId, static_cast<std::uint8_t>(0), "Overlay portal does NOT inherit ancestor clipId");
  Check(portalRect.layer >= UIOverlayPortalComponent::kDefaultDropdownLayer,
        "Overlay portal renders on top-most overlay layer above clipped container");
  Check(portalRect.right <= 800.0f && portalRect.left >= 0.0f, "Overlay portal clamped horizontally inside viewport");
  Check(portalRect.bottom <= 600.0f && portalRect.top >= 0.0f, "Overlay portal clamped vertically inside viewport");
  Check(portalRect.bottom <= anchorRect.top, "BelowOrAbove portal flips above anchor when near bottom edge");
}

void TestTooltipHoverDelayAndFocusTrigger() {
  std::cout << "[widgets] Tooltip hover delay and gamepad/keyboard focus trigger\n";
  WidgetTestHarness h(800, 600);

  const std::string oxml = R"(
<Canvas>
  <Panel style="width: 300px; height: 200px; clip: true;">
    <Button ref="saveBtn" text="Save" tooltip="Save your progress" tooltip-delay="0.35"
            style="width: 120px; height: 40px;" />
  </Panel>
</Canvas>
)";
  sol::table view = h.runtime->Mount(sol::make_object(h.lua, oxml), sol::nullopt).as<sol::table>();
  Check(view.valid(), "Tooltip OXML mounts cleanly");
  h.RunLayout();

  sol::table refs = view["refs"];
  sol::table btnRef = refs["saveBtn"];
  const Entity btnEnt = btnRef["entity"].get<Entity>();
  Check(h.registry.HasComponent<UITooltipComponent>(btnEnt), "Button has UITooltipComponent");
  const Entity portalEnt = h.registry.GetComponent<UITooltipComponent>(btnEnt).portalEntity;
  const auto& btnRect = h.registry.GetComponent<UIRectComponent>(btnEnt);
  const glm::vec2 center = btnRect.Center();

  // Hover mouse over button and tick less than delay
  h.MoveMouse(center.x, center.y);
  h.Buttons().TickWidgets(0.20f);
  Check(!h.registry.GetComponent<UITooltipComponent>(btnEnt).isVisible, "Tooltip hidden before hover delay elapses");
  Check(!h.registry.GetComponent<UIOverlayPortalComponent>(portalEnt).active, "Tooltip portal inactive before delay");

  // Tick past delay
  h.Buttons().TickWidgets(0.20f);
  h.RunLayout();
  Check(h.registry.GetComponent<UITooltipComponent>(btnEnt).isVisible, "Tooltip visible after hover delay");
  Check(h.registry.GetComponent<UIOverlayPortalComponent>(portalEnt).active, "Tooltip portal active after delay");
  CheckEq(h.registry.GetComponent<UIRectComponent>(portalEnt).clipId, static_cast<std::uint8_t>(0),
          "Tooltip portal is unclipped even inside clipped panel");

  // Move mouse away -> hides tooltip
  h.MoveMouse(700.0f, 500.0f);
  h.Buttons().TickWidgets(0.05f);
  Check(!h.registry.GetComponent<UITooltipComponent>(btnEnt).isVisible, "Tooltip hides when mouse leaves");

  // Gamepad/keyboard focus triggers tooltip immediately
  h.Buttons().SetFocus(btnEnt, true);
  h.Buttons().TickWidgets(0.016f);
  Check(h.registry.GetComponent<UITooltipComponent>(btnEnt).isVisible, "Tooltip reveals on keyboard/gamepad focus");
  Check(h.registry.GetComponent<UITooltipComponent>(btnEnt).triggeredByFocus, "Tooltip records focus trigger");
  Check(!h.registry.GetComponent<UIOverlayPortalComponent>(portalEnt).usePointerAnchor,
        "Focus-triggered tooltip anchors to widget rather than pointer");
}

void TestDropdownKeyboardGamepadAndDismissal() {
  std::cout << "[widgets] Dropdown/Select reactive binding, keyboard/gamepad nav, Escape & click-outside dismissal\n";
  WidgetTestHarness h(800, 600);

  sol::table ctx = h.runtime->CreateObservable(h.lua.create_table_with("quality", "low"));
  std::string lastChanged;
  sol::table controller = h.lua.create_table();
  controller.set_function("onQuality", [&](const sol::table&, const std::string& val) { lastChanged = val; });

  const std::string oxml = R"(
<Canvas>
  <Panel style="width: 300px; height: 120px; clip: true;">
    <Select ref="qualDd" bind-value="quality" on-change="onQuality" style="width: 160px; height: 32px;">
      <Option value="low" text="Low" />
      <Option value="med" text="Medium" />
      <Option value="high" text="High" />
    </Select>
  </Panel>
</Canvas>
)";
  sol::table opts = h.lua.create_table_with("context", ctx, "controller", controller);
  sol::table view = h.runtime->Mount(sol::make_object(h.lua, oxml), opts).as<sol::table>();
  h.RunLayout();

  sol::table ddRef = view["refs"]["qualDd"];
  const Entity ddEnt = ddRef["entity"].get<Entity>();
  Check(h.registry.HasComponent<UIDropdownComponent>(ddEnt), "Select alias creates UIDropdownComponent");
  CheckEq(ddRef["get_value"](ddRef).get<std::string>(), std::string("low"),
          "Initial Dropdown value matches bind-value");

  // Open via click on trigger
  const glm::vec2 triggerCenter = h.registry.GetComponent<UIRectComponent>(ddEnt).Center();
  h.ClickMouse(triggerCenter.x, triggerCenter.y);
  h.RunLayout();
  Check(h.registry.GetComponent<UIDropdownComponent>(ddEnt).isOpen, "Clicking Dropdown trigger opens menu");
  const Entity menuEnt = h.registry.GetComponent<UIDropdownComponent>(ddEnt).menuEntity;
  CheckEq(h.registry.GetComponent<UIRectComponent>(menuEnt).clipId, static_cast<std::uint8_t>(0),
          "Open Dropdown menu portal is unclipped");

  // Keyboard Down -> Down -> Enter selects "high"
  h.PressKey(SDLK_DOWN);
  h.PressKey(SDLK_DOWN);
  CheckEq(h.registry.GetComponent<UIDropdownComponent>(ddEnt).highlightedIndex, 2, "Keyboard Down navigates options");
  h.PressKey(SDLK_RETURN);
  Check(!h.registry.GetComponent<UIDropdownComponent>(ddEnt).isOpen, "Enter closes Dropdown after selection");
  CheckEq(ctx["quality"].get<std::string>(), std::string("high"), "Selecting option updates bind-value context");
  CheckEq(lastChanged, std::string("high"), "Selecting option invokes on-change controller");

  // Re-open and test Gamepad navigation (Up -> South selects "med")
  h.Buttons().OpenDropdown(ddEnt);
  h.PressGamepad(SDL_GAMEPAD_BUTTON_DPAD_UP, "dpad_up");
  h.PressGamepad(SDL_GAMEPAD_BUTTON_SOUTH, "south");
  CheckEq(ctx["quality"].get<std::string>(), std::string("med"), "Gamepad D-pad + South selects Medium");

  // Re-open and test Escape dismissal (value unchanged)
  h.Buttons().OpenDropdown(ddEnt);
  h.PressKey(SDLK_ESCAPE);
  Check(!h.registry.GetComponent<UIDropdownComponent>(ddEnt).isOpen, "Escape dismisses open Dropdown");
  CheckEq(ctx["quality"].get<std::string>(), std::string("med"), "Escape dismissal preserves value");

  // Re-open and test click-outside dismissal
  h.Buttons().OpenDropdown(ddEnt);
  h.RunLayout();
  h.ClickMouse(750.0f, 550.0f);
  Check(!h.registry.GetComponent<UIDropdownComponent>(ddEnt).isOpen, "Click outside dismisses open Dropdown");

  // Dynamic table-bound options ({value, label} and {value, text} entries)
  sol::table dynOpts = h.lua.create_table();
  dynOpts[1] = h.lua.create_table_with("value", "en", "label", "English");
  dynOpts[2] = h.lua.create_table_with("value", "ja", "text", "Japanese");
  sol::table dynCtx = h.runtime->CreateObservable(h.lua.create_table_with("lang", "ja", "langs", dynOpts));
  const std::string dynOxml = R"(<Canvas><Dropdown ref="langDd" options="{langs}" bind-value="lang" /></Canvas>)";
  sol::table dynView =
      h.runtime->Mount(sol::make_object(h.lua, dynOxml), h.lua.create_table_with("context", dynCtx)).as<sol::table>();
  const Entity dynEnt = dynView["refs"]["langDd"]["entity"].get<Entity>();
  CheckEq(h.registry.GetComponent<UIDropdownComponent>(dynEnt).options.size(), static_cast<std::size_t>(2),
          "Dynamic table-bound Dropdown populates 2 options");
  CheckEq(h.registry.GetComponent<UIDropdownComponent>(dynEnt).SelectedLabel(), std::string("Japanese"),
          "Dynamic table-bound Dropdown resolves text fallback label");

  // Reactive update of observable options table rebuilds option entities post-mount
  sol::table updatedOpts = h.lua.create_table();
  updatedOpts[1] = h.lua.create_table_with("value", "en", "label", "English");
  updatedOpts[2] = h.lua.create_table_with("value", "ja", "text", "Japanese");
  updatedOpts[3] = h.lua.create_table_with("value", "fr", "label", "French");
  dynCtx["langs"] = updatedOpts;
  CheckEq(h.registry.GetComponent<UIDropdownComponent>(dynEnt).options.size(), static_cast<std::size_t>(3),
          "Reactive observable options update rebuilds Dropdown options");
}

void TestTextInputUtf8MaxLengthAndLifecycle() {
  std::cout << "[widgets] TextInput UTF-8 input, caret/backspace, max-length, isolation, and focus-loss stop\n";
  WidgetTestHarness h(800, 600);

  sol::table ctx = h.runtime->CreateObservable(h.lua.create_table_with("heroName", ""));
  std::string lastChange;
  std::string lastSubmit;
  int hotkeyClicks = 0;
  sol::table controller = h.lua.create_table();
  controller.set_function("onNameChange", [&](const sol::table&, const std::string& val) { lastChange = val; });
  controller.set_function("onNameSubmit", [&](const sol::table&, const std::string& val) { lastSubmit = val; });
  controller.set_function("onSpaceAction", [&](const sol::table&) { ++hotkeyClicks; });

  const std::string oxml = R"(
<Canvas>
  <Column>
    <TextInput ref="nameInput" placeholder="Enter name" max-length="10"
               bind-value="heroName" on-change="onNameChange" on-submit="onNameSubmit"
               style="width: 240px; height: 34px;" />
    <Button ref="spaceBtn" text="Pulse" key="space" on-click="onSpaceAction"
            style="width: 100px; height: 34px;" />
  </Column>
</Canvas>
)";
  sol::table opts = h.lua.create_table_with("context", ctx, "controller", controller);
  sol::table view = h.runtime->Mount(sol::make_object(h.lua, oxml), opts).as<sol::table>();
  h.RunLayout();

  sol::table inputRef = view["refs"]["nameInput"];
  const Entity inputEnt = inputRef["entity"].get<Entity>();
  Check(h.registry.HasComponent<UITextInputComponent>(inputEnt), "TextInput creates UITextInputComponent");

  // Focus starts SDL text input
  h.Buttons().SetFocus(inputEnt, true);
  Check(h.Buttons().HasActiveTextInput(), "Focused TextInput marks HasActiveTextInput");
  Check(h.Buttons().IsPlatformTextInputActive(), "Focusing TextInput starts SDL text input");
  CheckEq(h.Buttons().TextInputStartCount(), static_cast<std::uint64_t>(1), "StartTextInput called once on focus");

  // Synthetic UTF-8 input: "Café_テスト" (8 codepoints: C a f é _ テ ス ト)
  h.eventBus->EmitEvent<TextInputEvent>("Caf\xC3\xA9_\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88");
  CheckEq(h.registry.GetComponent<UITextInputComponent>(inputEnt).value,
          std::string("Caf\xC3\xA9_\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88"),
          "Multi-byte UTF-8 TextInputEvent inserted cleanly");
  CheckEq(ctx["heroName"].get<std::string>(), std::string("Caf\xC3\xA9_\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88"),
          "TextInput updates bind-value context");
  CheckEq(lastChange, std::string("Caf\xC3\xA9_\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88"),
          "TextInput invokes on-change callback");

  // Max-length clamp (10 codepoints): adding "12345" keeps only "12"
  h.eventBus->EmitEvent<TextInputEvent>("12345");
  CheckEq(octarine::utf8::CountCodepoints(h.registry.GetComponent<UITextInputComponent>(inputEnt).value),
          static_cast<std::size_t>(10), "max-length clamps in UTF-8 codepoints");
  CheckEq(h.registry.GetComponent<UITextInputComponent>(inputEnt).value,
          std::string("Caf\xC3\xA9_\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88"
                      "12"),
          "max-length preserves valid UTF-8 boundaries");

  // UTF-8 codepoint-aware Backspace (remove '2', '1', and 3-byte 'ト')
  h.PressKey(SDLK_BACKSPACE);
  h.PressKey(SDLK_BACKSPACE);
  h.PressKey(SDLK_BACKSPACE);
  CheckEq(h.registry.GetComponent<UITextInputComponent>(inputEnt).value,
          std::string("Caf\xC3\xA9_\xE3\x83\x86\xE3\x82\xB9"), "UTF-8 Backspace removes full 3-byte codepoint cleanly");

  // Caret Left across 'ス' (3 bytes) + Delete removes 'ス'
  h.PressKey(SDLK_LEFT);
  h.PressKey(SDLK_DELETE);
  CheckEq(h.registry.GetComponent<UITextInputComponent>(inputEnt).value, std::string("Caf\xC3\xA9_\xE3\x83\x86"),
          "UTF-8 Left + Delete removes full multi-byte codepoint");

  // Caret Left across 'テ', '_', 'é' -> insert 'X' before 'é'
  h.PressKey(SDLK_LEFT);
  h.PressKey(SDLK_LEFT);
  h.PressKey(SDLK_LEFT);
  h.eventBus->EmitEvent<TextInputEvent>("X");
  CheckEq(h.registry.GetComponent<UITextInputComponent>(inputEnt).value, std::string("CafX\xC3\xA9_\xE3\x83\x86"),
          "UTF-8 Left movement lands on exact multi-byte boundary before insertion");

  // Input isolation: Space key while focused must NOT trigger button hotkey
  h.PressKey(SDLK_SPACE, SDL_KMOD_NONE, SDL_SCANCODE_SPACE);
  CheckEq(hotkeyClicks, 0, "Space key suppressed from triggering UI button hotkey while TextInput focused");

  // IME composition event updates compositionText and clears on next commit
  h.eventBus->EmitEvent<TextEditingEvent>("\xE3\x81\x82", 0, 1);
  CheckEq(h.registry.GetComponent<UITextInputComponent>(inputEnt).compositionText, std::string("\xE3\x81\x82"),
          "TextEditingEvent stores IME preedit composition text");

  // Enter submits current value
  h.PressKey(SDLK_RETURN);
  CheckEq(lastSubmit, std::string("CafX\xC3\xA9_\xE3\x83\x86"), "Enter invokes on-submit callback with value");

  // Escape blurs and stops SDL text input
  h.PressKey(SDLK_ESCAPE);
  Check(!h.Buttons().HasActiveTextInput(), "Escape blurs TextInput cleanly");
  Check(!h.Buttons().IsPlatformTextInputActive(), "Escape stops SDL text input");
  CheckEq(h.Buttons().TextInputStopCount(), static_cast<std::uint64_t>(1), "StopTextInput called once on blur");

  // Re-focus and verify WindowLifecycleEvent::Reason::FocusLost stops text input
  h.Buttons().SetFocus(inputEnt, true);
  Check(h.Buttons().IsPlatformTextInputActive(), "Re-focusing restarts SDL text input");
  h.eventBus->EmitEvent<WindowLifecycleEvent>(false, false, false, false, WindowLifecycleEvent::Reason::FocusLost);
  Check(!h.Buttons().IsPlatformTextInputActive(), "Window focus-loss stops SDL text input");
  CheckEq(h.Buttons().TextInputStopCount(), static_cast<std::uint64_t>(2), "StopTextInput called on focus loss");

  // Re-focus and verify scene unload stops text input
  h.Buttons().SetFocus(inputEnt, true);
  h.Buttons().OnSceneUnload();
  Check(!h.Buttons().IsPlatformTextInputActive(), "Scene unload stops SDL text input");
  CheckEq(h.Buttons().TextInputStopCount(), static_cast<std::uint64_t>(3), "StopTextInput called on scene unload");
}

void TestTooltipElementAndReactiveInterpolation() {
  std::cout << "[widgets] Tooltip element syntax and reactive tooltip attribute interpolation\n";
  WidgetTestHarness h(800, 600);

  sol::table ctx = h.runtime->CreateObservable(h.lua.create_table_with("charges", 3, "detail", "Arcane"));
  const std::string oxml = R"(
<Canvas>
  <Column>
    <Button ref="attrBtn" text="Cast" tooltip="Charges: {charges}" tooltip-delay="0.1"
            style="width: 120px; height: 36px;" />
    <Button ref="childBtn" text="Inspect" style="width: 120px; height: 36px;">
      <Tooltip text="School: {detail}" delay="0.15" />
    </Button>
    <Image ref="imgTip" sprite="missing_icon" tooltip="Icon tip" style="width: 32px; height: 32px;" />
  </Column>
</Canvas>
)";
  sol::table view =
      h.runtime->Mount(sol::make_object(h.lua, oxml), h.lua.create_table_with("context", ctx)).as<sol::table>();
  h.RunLayout();

  const Entity attrEnt = view["refs"]["attrBtn"]["entity"].get<Entity>();
  const Entity childEnt = view["refs"]["childBtn"]["entity"].get<Entity>();
  const Entity imgEnt = view["refs"]["imgTip"]["entity"].get<Entity>();
  CheckEq(h.registry.GetComponent<UITooltipComponent>(attrEnt).text, std::string("Charges: 3"),
          "Reactive tooltip attribute evaluates initial interpolation");
  CheckEq(h.registry.GetComponent<UITooltipComponent>(childEnt).text, std::string("School: Arcane"),
          "Child <Tooltip> element attaches UITooltipComponent to parent button");
  const Entity imgPortalEnt = h.registry.GetComponent<UITooltipComponent>(imgEnt).portalEntity;
  Check(!h.registry.HasComponent<SpriteComponent>(imgPortalEnt),
        "Tooltip portal does not inherit host widget sprite attribute");

  ctx["charges"] = 7;
  CheckEq(h.registry.GetComponent<UITooltipComponent>(attrEnt).text, std::string("Charges: 7"),
          "Reactive tooltip attribute updates when observable context changes");
}

void TestDropdownCsvOptionsRefMethodsAndCallbacks() {
  std::cout << "[widgets] Dropdown CSV options, ref get/set_value, on_change callback, and toggle click\n";
  WidgetTestHarness h(800, 600);

  const std::string oxml = R"(
<Canvas>
  <Dropdown ref="csvDd" options="Easy, Normal, Hard" value="Normal" style="width: 160px; height: 32px;" />
</Canvas>
)";
  sol::table view = h.runtime->Mount(sol::make_object(h.lua, oxml), sol::nullopt).as<sol::table>();
  h.RunLayout();

  sol::table ddRef = view["refs"]["csvDd"];
  const Entity ddEnt = ddRef["entity"].get<Entity>();
  CheckEq(h.registry.GetComponent<UIDropdownComponent>(ddEnt).options.size(), static_cast<std::size_t>(3),
          "CSV options attribute populates 3 dropdown options");
  CheckEq(ddRef["get_value"](ddRef).get<std::string>(), std::string("Normal"), "Initial CSV value matches value attr");

  std::string refCbVal = "sentinel";
  sol::table ddCbs = h.lua.create_table();
  ddCbs.set_function("onChange", [&](const std::string& v) { refCbVal = v; });
  ddRef["on"](ddRef, "change", ddCbs["onChange"]);

  ddRef["set_value"](ddRef, "Hard");
  CheckEq(ddRef["get_value"](ddRef).get<std::string>(), std::string("Hard"), "Ref set_value updates dropdown value");

  // Click trigger opens, second click closes
  const glm::vec2 center = h.registry.GetComponent<UIRectComponent>(ddEnt).Center();
  h.ClickMouse(center.x, center.y);
  Check(h.registry.GetComponent<UIDropdownComponent>(ddEnt).isOpen, "First trigger click opens CSV dropdown");
  h.ClickMouse(center.x, center.y);
  Check(!h.registry.GetComponent<UIDropdownComponent>(ddEnt).isOpen, "Second trigger click closes CSV dropdown");

  // Select option via UIButtonSystem fires ref on_change callback
  h.Buttons().SelectDropdownOption(ddEnt, 0);
  CheckEq(refCbVal, std::string("Easy"), "Selecting dropdown option fires ref on_change callback");
}

void TestTextInputSelectionClipboardNavigationAndPassword() {
  std::cout << "[widgets] TextInput selection, clipboard, Home/End/Right, password, blink, and ref methods\n";
  WidgetTestHarness h(800, 600);

  sol::table ctx = h.runtime->CreateObservable(h.lua.create_table_with("secret", "abc"));
  const std::string oxml = R"(
<Canvas>
  <Column>
    <TextInput ref="pwInput" bind-value="secret" password="true" max-length="8"
               placeholder="Pass" style="width: 200px; height: 32px;" />
    <TextInput ref="plainInput" value="hello world" max-length="16"
               style="width: 200px; height: 32px;" />
  </Column>
</Canvas>
)";
  sol::table view =
      h.runtime->Mount(sol::make_object(h.lua, oxml), h.lua.create_table_with("context", ctx)).as<sol::table>();
  h.RunLayout();

  sol::table pwRef = view["refs"]["pwInput"];
  sol::table plainRef = view["refs"]["plainInput"];
  const Entity pwEnt = pwRef["entity"].get<Entity>();
  const Entity plainEnt = plainRef["entity"].get<Entity>();

  std::string refChanged = "sentinel";
  std::string refSubmitted = "sentinel";
  sol::table tiCbs = h.lua.create_table();
  tiCbs.set_function("onChange", [&](const std::string& v) { refChanged = v; });
  tiCbs.set_function("onSubmit", [&](const std::string& v) { refSubmitted = v; });
  plainRef["on"](plainRef, "change", tiCbs["onChange"]);
  plainRef["on"](plainRef, "submit", tiCbs["onSubmit"]);

  // Password display masks characters with '*'
  const Entity pwLblEnt = h.registry.GetComponent<UITextInputComponent>(pwEnt).textEntity;
  CheckEq(h.registry.GetComponent<TextLabelComponent>(pwLblEnt).text, std::string("***"),
          "Password TextInput masks characters as asterisks");

  // External observable update truncates to max-length and updates TextInput
  ctx["secret"] = "1234567890";
  CheckEq(pwRef["get_value"](pwRef).get<std::string>(), std::string("12345678"),
          "Observable update clamps TextInput to max-length");

  // Ref set_value updates TextInput directly
  pwRef["set_value"](pwRef, "ok");
  CheckEq(pwRef["get_value"](pwRef).get<std::string>(), std::string("ok"), "Ref set_value updates TextInput value");

  // Focus transition from pwInput -> plainInput blurs pwInput cleanly
  h.Buttons().SetFocus(pwEnt, true);
  h.PressKey(SDLK_LEFT);
  CheckEq(h.registry.GetComponent<TextLabelComponent>(pwLblEnt).text, std::string("*|*"),
          "Password TextInput renders caret at current codepoint offset");
  h.Buttons().TickWidgets(1.25f);
  h.Buttons().SetFocus(plainEnt, true);
  Check(!h.registry.GetComponent<UITextInputComponent>(pwEnt).isFocused,
        "Focusing second TextInput blurs first TextInput");
  Check(h.Buttons().ActiveTextInputEntity() == plainEnt, "ActiveTextInputEntity tracks focused input");

  // Navigation: Home, Right, Shift+Right, End
  h.PressKey(SDLK_HOME);
  CheckEq(h.registry.GetComponent<UITextInputComponent>(plainEnt).caretBytePos, static_cast<std::size_t>(0),
          "Home moves caret to start");
  h.PressKey(SDLK_RIGHT);
  CheckEq(h.registry.GetComponent<UITextInputComponent>(plainEnt).caretBytePos, static_cast<std::size_t>(1),
          "Right moves caret forward by one codepoint");
  h.PressKey(SDLK_END);
  CheckEq(h.registry.GetComponent<UITextInputComponent>(plainEnt).caretBytePos, std::string("hello world").size(),
          "End moves caret to end");

  // Clipboard shortcuts: Ctrl+A, Ctrl+C, Ctrl+X, Ctrl+V
  h.PressKey(SDLK_A, SDL_KMOD_CTRL);
  Check(h.registry.GetComponent<UITextInputComponent>(plainEnt).HasSelection(), "Ctrl+A selects all text");
  h.PressKey(SDLK_C, SDL_KMOD_CTRL);
  h.PressKey(SDLK_X, SDL_KMOD_CTRL);
  CheckEq(h.registry.GetComponent<UITextInputComponent>(plainEnt).value, std::string(""),
          "Ctrl+X cuts selected text to empty");
  CheckEq(refChanged, std::string(""), "Ctrl+X invokes ref on_change callback");
  h.PressKey(SDLK_V, SDL_KMOD_CTRL);
  if (SDL_HasClipboardText()) {
    CheckEq(h.registry.GetComponent<UITextInputComponent>(plainEnt).value, std::string("hello world"),
            "Ctrl+V pastes clipboard text back into input");
  }

  // Select all and replace by typing + submit
  h.eventBus->EmitEvent<TextInputEvent>("temp");
  h.PressKey(SDLK_A, SDL_KMOD_CTRL);
  h.eventBus->EmitEvent<TextInputEvent>("done");
  CheckEq(h.registry.GetComponent<UITextInputComponent>(plainEnt).value, std::string("done"),
          "Typing with active selection replaces selected text");
  h.PressKey(SDLK_RETURN);
  CheckEq(refSubmitted, std::string("done"), "Enter invokes ref on_submit callback");

  // Unmounting view while TextInput is focused stops platform text input
  view["unmount"](view);
  Check(!h.Buttons().IsPlatformTextInputActive(), "Unmounting view with focused TextInput stops SDL text input");
}

}  // namespace

OCTARINE_TEST_SUITE(UIWidgetsTest) {
  TestOxmlContractForNewWidgets();
  TestOverlayPortalUnclippedAndClamped();
  TestTooltipHoverDelayAndFocusTrigger();
  TestDropdownKeyboardGamepadAndDismissal();
  TestTextInputUtf8MaxLengthAndLifecycle();
  TestTooltipElementAndReactiveInterpolation();
  TestDropdownCsvOptionsRefMethodsAndCallbacks();
  TestTextInputSelectionClipboardNavigationAndPassword();
  return octarine::test::ReportSummary("UIWidgetsTest");
}
