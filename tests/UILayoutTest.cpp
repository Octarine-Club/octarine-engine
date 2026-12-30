#include <SDL3/SDL.h>
#include <SDL3_image/SDL_image.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include "AssetManager/AssetCatalog.h"
#include "AssetManager/AssetManager.h"
#include "AssetManager/AssetPak.h"
#include "Components/CameraComponents.h"
#include "Components/SpriteComponent.h"
#include "Components/SquarePrimitiveComponent.h"
#include "Components/TextLabelComponent.h"
#include "Components/UIAnchorComponent.h"
#include "Components/UIButtonComponent.h"
#include "Components/UICanvasComponent.h"
#include "Components/UIClipComponent.h"
#include "Components/UIFlexComponent.h"
#include "Components/UILayoutBoxComponent.h"
#include "Components/UINineSliceComponent.h"
#include "Components/UIRectComponent.h"
#include "Components/UIScrollComponent.h"
#include "Components/UIStyleStateComponent.h"
#include "Components/UIZIndexComponent.h"
#include "ECS/Registry.h"
#include "Engine/EngineContext.h"
#include "EventBus/EventBus.h"
#include "Events/AudioPlayEvent.h"
#include "Events/KeyInputEvent.h"
#include "Events/MouseInputEvent.h"
#include "Events/MouseWheelEvent.h"
#include "Game/Game.h"
#include "Game/GameConfig.h"
#include "Lua/Bindings/InputSystemLuaBinding.h"
#include "Lua/Bindings/TextLabelComponentLuaBinding.h"
#include "Lua/Bindings/UIStyleStateComponentLuaBinding.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/Modules/DevModuleLuaBinding.h"
#include "Lua/Modules/UIModuleLuaBinding.h"
#include "Renderer/RenderKey.h"
#include "Renderer/RenderQueue.h"
#include "Systems/RenderTextSystem.h"
#include "Systems/RenderUIPrimitiveSystem.h"
#include "Systems/RenderUISpriteSystem.h"
#include "Systems/TransformSystem.h"
#include "Systems/UIButtonSystem.h"
#include "Systems/UILayoutSystem.h"
#include "TestHarness.h"
#include "UI/OssParser.h"
#include "UI/OxmlParser.h"
#include "UI/UIRuntime.h"
#include "stb/stb_image_write.h"

#ifndef OCTARINE_SHIPPED
#include "Dev/DevListenDispatch.h"
#include "UI/UIPreviewer.h"
#endif

using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

void TestRenderKeySizeAndTextSortOrder() {
  std::cout << "[phase1] RenderKey 80-byte invariant and TEXT sort precedence\n";
  CheckEq(sizeof(RenderKey), static_cast<size_t>(80), "sizeof(RenderKey) remains 80 bytes with clipId");

  const std::uint64_t capKey = RenderKey::ComputeSortKey(1, 32.0f, RenderableType::CAPSULE_PRIMITIVE, nullptr);
  const std::uint64_t sqKey = RenderKey::ComputeSortKey(1, 32.0f, RenderableType::SQUARE_PRIMITIVE, nullptr);
  const std::uint64_t lineKey = RenderKey::ComputeSortKey(1, 32.0f, RenderableType::LINE_PRIMITIVE, nullptr);
  const std::uint64_t textKey = RenderKey::ComputeSortKey(1, 32.0f, RenderableType::TEXT, nullptr);
  Check(textKey > capKey, "TEXT sorts after CAPSULE_PRIMITIVE on same layer/depthBand (pill button fix)");
  Check(textKey > sqKey, "TEXT sorts after SQUARE_PRIMITIVE on same layer/depthBand");
  Check(textKey > lineKey, "TEXT sorts after LINE_PRIMITIVE on same layer/depthBand");
}

void TestUnitsMarginsAndSpaceBetween() {
  std::cout << "[phase1] UILayoutSystem resolves Px, Percent, Fr, margins, min/max, and SpaceBetween\n";
  Registry registry;
  GameConfig cfg{};
  cfg.windowWidth = 1000;
  cfg.windowHeight = 500;
  registry.Set<GameConfig>(cfg);
  registry.RegisterBulkSystem(UILayoutSystem());

  const Entity canvas = registry.CreateEntityWithBundle(UICanvasComponent(true, 1000.0f, 500.0f, 5));
  UIFlexComponent rowFlex(FlexDirection::Row, 0.0f, 0.0f, FlexAlign::Stretch, FlexAlign::Stretch);
  registry.AddComponent(canvas, rowFlex);

  // Child 1: 20% width (200px) with 10px left/right margin (total 220px)
  UILayoutBoxComponent box1;
  box1.SetWidthPercent(20.0f);
  box1.marginLeft = 10.0f;
  box1.marginRight = 10.0f;
  const Entity c1 = registry.CreateEntityWithBundle(box1);
  registry.SetParent(c1, canvas);

  // Child 2: 1fr
  UILayoutBoxComponent box2;
  box2.SetWidthFr(1.0f);
  const Entity c2 = registry.CreateEntityWithBundle(box2);
  registry.SetParent(c2, canvas);

  // Child 3: 3fr
  UILayoutBoxComponent box3;
  box3.SetWidthFr(3.0f);
  const Entity c3 = registry.CreateEntityWithBundle(box3);
  registry.SetParent(c3, canvas);

  registry.Update(0.016f);
  registry.ValidateInvariants();

  // Remaining space = 1000 - 220 = 780. 1fr = 195, 3fr = 585.
  const auto& r1 = registry.GetComponent<UIRectComponent>(c1);
  const auto& r2 = registry.GetComponent<UIRectComponent>(c2);
  const auto& r3 = registry.GetComponent<UIRectComponent>(c3);
  CheckEq(r1.left, 10.0f, "c1 left offset by marginLeft");
  CheckEq(r1.Width(), 200.0f, "c1 20% of 1000 = 200");
  CheckEq(r2.left, 220.0f, "c2 starts after c1 + marginRight");
  CheckEq(r2.Width(), 195.0f, "c2 1fr gets 1/4 of 780 = 195");
  CheckEq(r3.left, 415.0f, "c3 starts after c2");
  CheckEq(r3.Width(), 585.0f, "c3 3fr gets 3/4 of 780 = 585");

  // Test SpaceBetween when all children have fixed px widths
  box2.SetWidthPx(100.0f);
  box3.SetWidthPx(100.0f);
  box1.SetMargin(0.0f);
  box1.SetWidthPx(100.0f);
  registry.GetComponent<UILayoutBoxComponent>(c1) = box1;
  registry.GetComponent<UILayoutBoxComponent>(c2) = box2;
  registry.GetComponent<UILayoutBoxComponent>(c3) = box3;
  registry.GetComponent<UIFlexComponent>(canvas).justify = FlexAlign::SpaceBetween;

  registry.Update(0.016f);
  CheckEq(registry.GetComponent<UIRectComponent>(c1).left, 0.0f, "SpaceBetween first child at 0");
  CheckEq(registry.GetComponent<UIRectComponent>(c2).left, 450.0f, "SpaceBetween middle child centered at 450");
  CheckEq(registry.GetComponent<UIRectComponent>(c3).left, 900.0f, "SpaceBetween last child at 900");
}

void TestIntrinsicAutoSizingAndVisibility() {
  std::cout << "[phase1] Intrinsic Auto sizing (TextLabel + nested Row) and visible=false culling\n";
  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<RenderQueue>(RenderQueue(64));
  registry.RegisterBulkSystem(UILayoutSystem());
  registry.RegisterBulkSystem(RenderUIPrimitiveSystem());

  const Entity canvas = registry.CreateEntityWithBundle(UICanvasComponent(true, 800.0f, 600.0f, 1));
  UIFlexComponent rootFlex(FlexDirection::Row, 0.0f, 0.0f, FlexAlign::Start, FlexAlign::Start);
  registry.AddComponent(canvas, rootFlex);

  // Auto-sized badge container wrapping a 10-char text label ("0123456789" at font size 20 -> 10 * 11 = 110px + 20px
  // pad = 130px)
  UIFlexComponent badgeFlex(FlexDirection::Row, 0.0f, 10.0f, FlexAlign::Center, FlexAlign::Start);
  UILayoutBoxComponent badgeBox;
  badgeBox.widthUnit = UIUnit::Auto;
  badgeBox.heightUnit = UIUnit::Auto;
  const Entity badge = registry.CreateEntityWithBundle(badgeFlex, badgeBox, SquarePrimitiveComponent{});
  registry.SetParent(badge, canvas);

  TextLabelComponent lbl({0.0f, 0.0f}, 0, "0123456789", "default-20");
  UILayoutBoxComponent lblBox;
  lblBox.widthUnit = UIUnit::Auto;
  lblBox.heightUnit = UIUnit::Auto;
  const Entity lblEntity = registry.CreateEntityWithBundle(lbl, lblBox);
  registry.SetParent(lblEntity, badge);

  registry.Update(0.016f);
  const auto& badgeRect = registry.GetComponent<UIRectComponent>(badge);
  CheckEq(badgeRect.Width(), 130.0f, "Auto container width = text intrinsic width (110) + padding (20)");
  CheckEq(badgeRect.Height(), 40.0f, "Auto container height = text intrinsic height (20) + padding (20)");
  CheckEq(registry.Get<RenderQueue>().Size(), static_cast<size_t>(1), "Visible badge square emitted to RenderQueue");

  // Hide the badge and verify subtree culling
  registry.Get<RenderQueue>().Clear();
  registry.GetComponent<UILayoutBoxComponent>(badge).visible = false;
  registry.Update(0.016f);
  Check(!registry.GetComponent<UIRectComponent>(badge).visible, "badge rect marked invisible");
  Check(!registry.GetComponent<UIRectComponent>(lblEntity).visible, "child label rect marked invisible");
  CheckEq(registry.Get<RenderQueue>().Size(), static_cast<size_t>(0), "Hidden badge emits zero render commands");
}

void TestScissorClippingAndProgressBarTrack() {
  std::cout << "[phase1] UIClipComponent intersection + layer bump and SquarePrimitive trackColor\n";
  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<RenderQueue>(RenderQueue(64));
  registry.RegisterBulkSystem(UILayoutSystem());
  registry.RegisterBulkSystem(RenderUIPrimitiveSystem());

  const Entity canvas = registry.CreateEntityWithBundle(UICanvasComponent(true, 800.0f, 600.0f, 2));

  // Scroll viewport with UIClipComponent at (50, 50, 200x100)
  UILayoutBoxComponent clipBox;
  clipBox.SetWidthPx(200.0f);
  clipBox.SetHeightPx(100.0f);
  clipBox.marginLeft = 50.0f;
  clipBox.marginTop = 50.0f;
  const Entity viewport = registry.CreateEntityWithBundle(clipBox, UIClipComponent{});
  registry.SetParent(viewport, canvas);

  // Progress bar inside clipped viewport with 50% fillRatio + trackColor + border
  UILayoutBoxComponent barBox;
  barBox.SetWidthPx(160.0f);
  barBox.SetHeightPx(20.0f);
  SquarePrimitiveComponent barSq;
  barSq.color = {0, 255, 0, 255};
  barSq.trackColor = {40, 40, 40, 255};
  barSq.fillRatio = 0.5f;
  const Entity bar = registry.CreateEntityWithBundle(barBox, barSq);
  registry.SetParent(bar, viewport);

  registry.Update(0.016f);

  const auto& vpRect = registry.GetComponent<UIRectComponent>(viewport);
  const auto& barRect = registry.GetComponent<UIRectComponent>(bar);
  Check(vpRect.clipId != 0, "viewport registered non-zero clipId in RenderQueue");
  CheckEq(barRect.clipId, vpRect.clipId, "child inherits viewport clipId");
  CheckEq(barRect.layer, 3, "UIClipComponent bumps layer from 2 to 3 to prevent sibling interleaving");

  auto& rq = registry.Get<RenderQueue>();
  const SDL_Rect* clip = rq.GetClipRect(barRect.clipId);
  Check(clip != nullptr, "RenderQueue resolves clipId to SDL_Rect");
  if (clip) {
    CheckEq(clip->x, 50, "clip.x == 50");
    CheckEq(clip->y, 50, "clip.y == 50");
    CheckEq(clip->w, 200, "clip.w == 200");
    CheckEq(clip->h, 100, "clip.h == 100");
  }

  // Track rect (160w) + Fill rect (80w) = 2 commands, both carrying clipId
  CheckEq(rq.Size(), static_cast<size_t>(2), "ProgressBar emits track command + fill command");
  rq.Sort();
  auto it = rq.begin();
  CheckEq(it->clipId, barRect.clipId, "track command preserves clipId");
  CheckEq(it->payload.square.destRect.w, 160.0f, "track command spans full 160px width");
  ++it;
  CheckEq(it->clipId, barRect.clipId, "fill command preserves clipId");
  CheckEq(it->payload.square.destRect.w, 80.0f, "fill command spans 50% (80px) width");
}

void TestNineSliceEmission() {
  std::cout << "[phase1] RenderUISpriteSystem emits 9 sliced quads for UINineSliceComponent\n";
  RenderQueue rq(32);
  const UIRectComponent rect(10.0f, 20.0f, 110.0f, 70.0f, 4);  // 100x50
  SpriteComponent sprite("panel_bg", 32, 32, 0);
  const UINineSliceComponent nine(8.0f, 6.0f, 8.0f, 6.0f);
  const SDL_FRect atlasOffset{100.0f, 200.0f, 32.0f, 32.0f};

  RenderUISpriteSystem::EmitNineSlice(rq, rect, sprite, nine, nullptr, atlasOffset);
  CheckEq(rq.Size(), static_cast<size_t>(9), "9-slice sprite emits 9 SpriteCommands");

  auto it = rq.begin();
  // Top-left corner: dest (10, 20, 8x6), src (100, 200, 8x6)
  CheckEq(it->payload.sprite.destX, 10.0f, "TL destX");
  CheckEq(it->payload.sprite.destY, 20.0f, "TL destY");
  CheckEq(it->payload.sprite.destW, 8.0f, "TL destW");
  CheckEq(it->payload.sprite.destH, 6.0f, "TL destH");
  CheckEq(it->payload.sprite.srcRect.x, 100.0f, "TL srcX includes atlasOffset");
  CheckEq(it->payload.sprite.srcRect.y, 200.0f, "TL srcY includes atlasOffset");
  ++it;
  // Top-center edge: dest (18, 20, 84x6), src (108, 200, 16x6)
  CheckEq(it->payload.sprite.destX, 18.0f, "TC destX");
  CheckEq(it->payload.sprite.destW, 84.0f, "TC stretched width = 100 - 8 - 8");
  CheckEq(it->payload.sprite.srcRect.w, 16.0f, "TC srcW = 32 - 8 - 8");
}

void TestPhase2FocusZOrderClipAndStyleStates() {
  std::cout << "[phase2] Topmost Z-order hit stop, clip-rect hit culling, focus nav, scroll wheel, and UIStyleState\n";
  sol::state lua;
  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<RenderQueue>(RenderQueue(64));
  auto eventBus = std::make_unique<EventBus>();
  auto& btnSys = registry.Set<UIButtonSystem>(UIButtonSystem());
  btnSys.Init(&registry, eventBus);
  registry.RegisterBulkSystem(UILayoutSystem());
  registry.RegisterBulkSystem(RenderUIPrimitiveSystem());

  const Entity canvas = registry.CreateEntityWithBundle(UICanvasComponent(true, 800.0f, 600.0f, 1));

  // Two overlapping buttons at (100, 100, 120x40): lower on layer 1, modal upper on layer 5
  int lowerClicks = 0;
  int upperClicks = 0;
  lua.open_libraries(sol::lib::base);
  lua["on_lower"] = [&]() { ++lowerClicks; };
  lua["on_upper"] = [&]() { ++upperClicks; };

  UIButtonComponent lowerBtn;
  lowerBtn.clickFunction = lua["on_lower"];
  UIFocusComponent lowerFoc;
  lowerFoc.tabIndex = 1;
  const Entity lower = registry.CreateEntityWithBundle(UIRectComponent(100.0f, 100.0f, 220.0f, 140.0f, 1), lowerBtn,
                                                       lowerFoc, SquarePrimitiveComponent{});

  UIButtonComponent upperBtn;
  upperBtn.clickFunction = lua["on_upper"];
  UIFocusComponent upperFoc;
  upperFoc.tabIndex = 2;
  UIStyleStateComponent styleState;
  styleState.checked.SetBg({212, 175, 55, 255});
  styleState.hover.SetBorder({255, 255, 0, 255});
  SquarePrimitiveComponent upperSq;
  upperSq.color = {30, 30, 40, 255};
  upperSq.borderThickness = 2.0f;
  upperSq.borderColor = {100, 100, 100, 255};
  const Entity upper = registry.CreateEntityWithBundle(UIRectComponent(100.0f, 100.0f, 220.0f, 140.0f, 5), upperBtn,
                                                       upperFoc, styleState, upperSq);

  // Click at (150, 120): only upper button (layer 5) should fire, not lower (layer 1)
  SDL_MouseButtonEvent clickEv{};
  clickEv.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
  clickEv.button = 1;
  clickEv.x = 150.0f;
  clickEv.y = 120.0f;
  eventBus->EmitEvent<MouseInputEvent>(clickEv);

  CheckEq(upperClicks, 1, "Topmost modal button (layer 5) receives click");
  CheckEq(lowerClicks, 0, "Overlapped lower button (layer 1) does not receive click-through");
  Check(registry.GetComponent<UIFocusComponent>(upper).isFocused, "Clicked button receives focus");

  // Tab navigation cycles focus to lower (tabIndex 1) then back to upper (tabIndex 2)
  eventBus->EmitEvent<KeyInputEvent>(SDLK_TAB, static_cast<SDL_Keymod>(SDL_KMOD_NONE), true);
  Check(registry.GetComponent<UIFocusComponent>(lower).isFocused, "Tab moves focus to lower button");
  Check(!registry.GetComponent<UIFocusComponent>(upper).isFocused, "Upper button loses focus on Tab");

  // Pressing Enter triggers the currently focused button (lower)
  eventBus->EmitEvent<KeyInputEvent>(SDLK_RETURN, static_cast<SDL_Keymod>(SDL_KMOD_NONE), true);
  CheckEq(lowerClicks, 1, "Pressing Return activates focused button");

  // Check :checked style state resolution on upper
  registry.GetComponent<UIFocusComponent>(upper).isChecked = true;
  registry.GetComponent<UIButtonComponent>(upper).isPressed = false;
  registry.GetComponent<UIButtonComponent>(upper).isHovered = false;
  const auto resolved =
      octarine::ui::ResolveVisualState(&registry, upper, upperSq.color, upperSq.borderColor, {255, 255, 255, 255});
  CheckEq(resolved.bg.r, static_cast<std::uint8_t>(212), ":checked patch overrides background color R");
  CheckEq(resolved.bg.g, static_cast<std::uint8_t>(175), ":checked patch overrides background color G");

  // ScrollView wheel test: viewport 200x100 with 3 children of 60px height each (= 180px contentHeight)
  UIFlexComponent scrollFlex(FlexDirection::Column, 0.0f, 0.0f, FlexAlign::Stretch, FlexAlign::Start);
  UILayoutBoxComponent scrollBox;
  scrollBox.SetWidthPx(200.0f);
  scrollBox.SetHeightPx(100.0f);
  scrollBox.marginLeft = 400.0f;
  scrollBox.marginTop = 100.0f;
  UIScrollComponent scrollComp;
  scrollComp.wheelStep = 25.0f;
  const Entity scrollView = registry.CreateEntityWithBundle(scrollFlex, scrollBox, scrollComp, UIClipComponent{});
  registry.SetParent(scrollView, canvas);

  for (int i = 0; i < 3; ++i) {
    UILayoutBoxComponent itemBox;
    itemBox.SetHeightPx(60.0f);
    const Entity item = registry.CreateEntityWithBundle(itemBox);
    registry.SetParent(item, scrollView);
  }
  registry.Update(0.016f);
  CheckEq(registry.GetComponent<UIScrollComponent>(scrollView).contentHeight, 180.0f,
          "ScrollView contentHeight measured as 3 * 60 = 180");

  // Hover inside ScrollView at (450, 150) and scroll wheel down (dy = -2.0 -> scrollY += 50)
  SDL_MouseButtonEvent moveEv{};
  moveEv.type = SDL_EVENT_MOUSE_MOTION;
  moveEv.x = 450.0f;
  moveEv.y = 150.0f;
  eventBus->EmitEvent<MouseInputEvent>(moveEv);
  eventBus->EmitEvent<MouseWheelEvent>(0.0f, -2.0f);
  CheckEq(registry.GetComponent<UIScrollComponent>(scrollView).scrollY, 50.0f, "Mouse wheel scrolls scrollY to 50");
}

void TestPhase3OxmlAndOssParsers() {
  std::cout << "[phase3] OxmlParser (.oxml) and OssParser (.oss) AST, variables, specificity, and pseudo-states\n";

  const char* oxmlSrc = R"(
    <OXML>
      <Style src="ui/theme.oss" />
      <Use name="Card" src="ui/card.oxml" />
      <Param name="title" default="Inventory" />
      <!-- Main HUD -->
      <Canvas id="hud">
        <Column class="panel primary" width="50%" padding="12 24">
          <Label ref="header" text="{title}" font="default-20" />
          <Button id="play-btn" text="Play &amp; Win" on-click="onPlay" />
          <Row each="item, idx in {items}" item-key="id">
            <Image sprite="sword_icon" />
          </Row>
        </Column>
      </Canvas>
    </OXML>
  )";

  const OxmlParseResult oxmlRes = OxmlParser::Parse(oxmlSrc);
  Check(oxmlRes.ok, "OxmlParser parses valid .oxml document");
  CheckEq(oxmlRes.document.styles.size(), static_cast<size_t>(1), "1 <Style> import extracted");
  CheckEq(oxmlRes.document.uses.size(), static_cast<size_t>(1), "1 <Use> import extracted");
  CheckEq(oxmlRes.document.params.size(), static_cast<size_t>(1), "1 <Param> declaration extracted");
  CheckEq(oxmlRes.document.roots.size(), static_cast<size_t>(1), "1 root <Canvas> node extracted");

  const OxmlNode& col = oxmlRes.document.roots[0].children[0];
  CheckEq(col.children[1].GetAttr("text"), std::string("Play & Win"), "XML entities decoded in attributes");

  const OxmlEachClause eachClause = OxmlParser::ParseEachClause(col.children[2].GetAttr("each"));
  Check(eachClause.valid, "ParseEachClause parses 'item, idx in {items}'");
  CheckEq(eachClause.itemVar, std::string("item"), "each itemVar == item");
  CheckEq(eachClause.indexVar, std::string("idx"), "each indexVar == idx");
  CheckEq(eachClause.listExpr, std::string("items"), "each listExpr == items");

  const OxmlAssetRefs refs = OxmlParser::CollectStaticAssetRefs(oxmlRes.document);
  CheckEq(refs.spriteIds.size(), static_cast<size_t>(1), "Static sprite ref 'sword_icon' collected for bake");
  CheckEq(refs.fontIds.size(), static_cast<size_t>(1), "Static font ref 'default-20' collected for bake");

  const char* ossSrc = R"(
    :root {
      --gold: #FFD166;
      --panel-bg: rgba(20, 16, 28, 0.9);
      --btn-h: 44px;
    }
    Button {
      height: var(--btn-h);
      background-color: #2A223E;
      color: #FFFFFF;
    }
    .primary {
      background-color: #3B2F5E;
    }
    #play-btn {
      width: 240px;
    }
    Button:hover {
      background-color: #524382;
      border-color: var(--gold);
    }
    Button:checked {
      background-color: var(--gold);
    }
  )";

  const OssParseResult ossRes = OssParser::Parse(ossSrc);
  Check(ossRes.ok, "OssParser parses valid .oss stylesheet");
  const OssResolvedStyle resolved = ossRes.stylesheet.Resolve("Button", {"primary"}, "play-btn", {{"margin", "8 16"}});
  CheckEq(resolved.Get("height"), std::string("44px"), "var(--btn-h) resolved from :root");
  CheckEq(resolved.Get("background-color"), std::string("#3B2F5E"), ".primary class overrides Button tag rule");
  CheckEq(resolved.Get("width"), std::string("240px"), "#play-btn ID rule applied");
  CheckEq(resolved.Get("margin"), std::string("8 16"), "Inline style merged");
  Check(resolved.HasPseudoStates(), "Pseudo-states (:hover, :checked) detected");

  const UIStyleStateComponent stateComp = resolved.BuildStyleStateComponent();
  Check(stateComp.hover.HasBg(), ":hover background patch populated");
  Check(stateComp.hover.HasBorder(), ":hover border patch populated with var(--gold)");
  CheckEq(stateComp.hover.borderColor.r, static_cast<uint8_t>(0xFF), ":hover border R == 0xFF");
  CheckEq(stateComp.hover.borderColor.g, static_cast<uint8_t>(0xD1), ":hover border G == 0xD1");
  Check(stateComp.checked.HasBg(), ":checked background patch populated");
}

void TestPhase4UnifiedSpineMountBindingsAndWidgets() {
  std::cout << "[phase4] Unified Spine: ui.mount, ui.observable, refs, if/each, RadioGroup, Toggle, Slider, and custom "
               "widgets\n";
  sol::state lua;
  Registry registry;
  GameConfig cfg{};
  cfg.windowWidth = 1280;
  cfg.windowHeight = 720;
  registry.Set<GameConfig>(cfg);
  registry.RegisterBulkSystem(UILayoutSystem());

  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);

  UIRuntime uiRuntime(&lua, &registry, nullptr);
  sol::table uiTbl = lua.create_table();
  uiRuntime.InstallLuaFunctions(uiTbl);
  lua["ui"] = uiTbl;

  // Register a custom reusable primitive widget in Lua
  lua.script(R"(
    ui.register_widget("StatBadge", {
      props = { label = "STAT", val = "0" },
      template = [[
        <Row width="120px" height="28px">
          <Label text="{label}: {val}" />
        </Row>
      ]],
      on_mount = function(ctx)
        _G.badge_mounted = true
      end,
      on_prop_changed = function(ctx, k, v)
        _G.last_badge_prop = k .. "=" .. tostring(v)
      end,
      on_unmount = function(ctx)
        _G.badge_unmounted = true
      end
    })
  )");

  const char* viewXml = R"(
    <OXML>
      <Canvas width="800px" height="600px">
        <Column width="100%" height="100%" padding="16" gap="8">
          <Label ref="hpLabel" text="HP: {hp}/{maxHp}" />
          <ProgressBar ref="hpBar" value="{hp / maxHp}" width="200px" height="20px" />
          <Label ref="lowHpBanner" if="{hp < 30}" text="LOW HEALTH!" />
          <Toggle ref="muteToggle" text="Mute" bind-value="muted" on-change="onMuteChange" width="120px" height="32px" />
          <RadioGroup bind-value="difficulty" on-change="onDiffChange" direction="row" gap="8">
            <RadioButton ref="rbEasy" value="easy" text="Easy" width="80px" height="32px" />
            <RadioButton ref="rbHard" value="hard" text="Hard" width="80px" height="32px" />
          </RadioGroup>
          <Slider ref="volSlider" min="0" max="100" step="5" bind-value="volume" on-change="onVolChange" width="200px" height="24px" />
          <StatBadge label="ATK" val="{atk}" />
          <Column ref="invList" width="200px" height="auto">
            <Label each="item in {items}" text="{item}" height="20px" />
          </Column>
          <Button ref="healBtn" text="Heal" on-click="onHeal" width="100px" height="36px" />
        </Column>
      </Canvas>
    </OXML>
  )";

  lua["view_xml"] = viewXml;
  lua.script(R"(
    vm = ui.observable({
      hp = 80,
      maxHp = 100,
      atk = 15,
      muted = false,
      difficulty = "easy",
      volume = 50,
      items = { "Sword", "Shield" }
    })

    controller = {
      heal_clicks = 0,
      last_diff = "",
      last_mute = false,
      onHeal = function(self)
        self.heal_clicks = self.heal_clicks + 1
        vm.hp = 100
      end,
      onDiffChange = function(self, val)
        self.last_diff = val
      end,
      onMuteChange = function(self, val)
        self.last_mute = val
      end
    }

    view = ui.mount(view_xml, {
      context = vm,
      controller = controller
    })
  )");

  registry.Update(0.016f);
  registry.ValidateInvariants();

  sol::table view = lua.get<sol::table>("view");
  sol::table refs = view.get<sol::table>("refs");
  auto refEnt = [&](const char* id) -> Entity { return refs.get<sol::table>(id).get<Entity>("entity"); };
  auto callRefStr = [&](const char* id, const char* fn) -> std::string {
    sol::table h = refs.get<sol::table>(id);
    return h.get<sol::protected_function>(fn)(h).get<std::string>();
  };
  auto callRefFloat = [&](const char* id, const char* fn) -> float {
    sol::table h = refs.get<sol::table>(id);
    return h.get<sol::protected_function>(fn)(h).get<float>();
  };
  auto callRefBool = [&](const char* id, const char* fn) -> bool {
    sol::table h = refs.get<sol::table>(id);
    return h.get<sol::protected_function>(fn)(h).get<bool>();
  };

  Check(lua.get_or("badge_mounted", false), "Custom widget StatBadge on_mount fired");

  // Verify initial bound values
  CheckEq(callRefStr("hpLabel", "get_text"), std::string("HP: 80/100"), "Initial interpolated text binding");
  Check(std::abs(callRefFloat("hpBar", "get_value") - 0.8f) < 0.001f, "Initial ProgressBar value {hp / maxHp} == 0.8");
  Check(!callRefBool("lowHpBanner", "is_visible"), "if='{hp < 30}' initially hidden when hp=80");

  // Verify initial RadioGroup state ("easy" checked, "hard" unchecked)
  Check(callRefBool("rbEasy", "is_checked"), "rbEasy initially checked from bind-value='difficulty'");
  Check(!callRefBool("rbHard", "is_checked"), "rbHard initially unchecked");

  // Verify repeater spawned 2 children under invList
  const Entity invListEnt = refEnt("invList");
  CheckEq(registry.GetChildren(invListEnt).size(), static_cast<size_t>(2), "each='item in {items}' spawned 2 labels");

  // Mutate observable VM: hp = 20, atk = 25, items = 3 items
  lua.script(R"(
    vm.hp = 20
    vm.atk = 25
    vm.items = { "Sword", "Shield", "Potion" }
  )");

  CheckEq(callRefStr("hpLabel", "get_text"), std::string("HP: 20/100"),
          "Observable mutation updates hpLabel text automatically");
  Check(std::abs(callRefFloat("hpBar", "get_value") - 0.2f) < 0.001f,
        "Observable mutation updates ProgressBar fillRatio to 0.2");
  Check(callRefBool("lowHpBanner", "is_visible"), "Observable mutation reveals lowHpBanner when hp < 30");
  CheckEq(lua.get_or("last_badge_prop", std::string("")), std::string("val=25"),
          "Custom widget on_prop_changed fired when bound prop changed");
  CheckEq(registry.GetChildren(invListEnt).size(), static_cast<size_t>(3),
          "Observable list update reconciles repeater to 3 children");

  // Simulate clicking the "Hard" RadioButton: should uncheck Easy, check Hard, and update vm.difficulty
  const Entity rbHardEnt = refEnt("rbHard");
  registry.GetComponent<UIButtonComponent>(rbHardEnt).clickFunction();
  Check(!callRefBool("rbEasy", "is_checked"), "Clicking Hard unchecks Easy radio button");
  Check(callRefBool("rbHard", "is_checked"), "Clicking Hard checks Hard radio button");
  CheckEq(lua.get<sol::table>("vm").get<std::string>("difficulty"), std::string("hard"),
          "RadioGroup two-way bind-value updates vm.difficulty to 'hard'");
  CheckEq(lua.get<sol::table>("controller").get<std::string>("last_diff"), std::string("hard"),
          "RadioGroup on-change controller callback received 'hard'");

  // Simulate clicking the Mute Toggle: should flip vm.muted to true
  const Entity muteEnt = refEnt("muteToggle");
  registry.GetComponent<UIButtonComponent>(muteEnt).clickFunction();
  Check(callRefBool("muteToggle", "is_checked"), "Toggle isChecked becomes true on click");
  Check(lua.get<sol::table>("vm").get<bool>("muted"), "Toggle two-way bind-value updates vm.muted to true");

  // Simulate clicking Heal button -> controller.onHeal sets vm.hp = 100
  const Entity healEnt = refEnt("healBtn");
  registry.GetComponent<UIButtonComponent>(healEnt).clickFunction();
  CheckEq(callRefStr("hpLabel", "get_text"), std::string("HP: 100/100"),
          "Button on-click controller callback mutated vm.hp -> updated label");

  // Unmount view and verify cleanup
  lua.script("view:unmount()");
  Check(lua.get_or("badge_unmounted", false), "Custom widget on_unmount fired on view:unmount()");
  CheckEq(registry.GetUserEntityCount(), static_cast<uint64_t>(0), "view:unmount() despawns all UI entities cleanly");
  registry.ValidateInvariants();
}

void TestFieldReportRegressionsAndWrapping() {
  std::cout << "[phase5] Field report regressions: non-UI children, <Use> if/ref/reactive params, dynamic class/style, "
               "and Label wrapping\n";
  sol::state lua;
  Registry registry;
  GameConfig cfg{};
  cfg.windowWidth = 800;
  cfg.windowHeight = 600;
  registry.Set<GameConfig>(cfg);
  registry.RegisterBulkSystem(UILayoutSystem());

  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);

  UIRuntime uiRuntime(&lua, &registry, nullptr);
  sol::table uiTbl = lua.create_table();
  uiRuntime.InstallLuaFunctions(uiTbl);
  lua["ui"] = uiTbl;

  // 1. Register a custom widget to test if/visible/ref on custom widget tags
  lua.script(R"(
    ui.register_widget("PillBadge", {
      props = { badge = "" },
      template = [[
        <Row width="80px" height="24px">
          <Label text="{badge}" />
        </Row>
      ]]
    })
  )");

  const char* xml = R"(
    <OXML>
      <Use name="ScreenHeader" src="&lt;OXML&gt;&lt;Param name='right_top' default='0' /&gt;&lt;Row width='200px' height='24px'&gt;&lt;Label text='{right_top}' /&gt;&lt;/Row&gt;&lt;/OXML&gt;" />
      <Canvas ref="rootCanvas" width="800px" height="600px" justify="center" align="center">
        <Column ref="card" width="240px" height="auto" padding="10" gap="8"
                background-color="{card_bg}" border-color="{card_border}" border-width="2">
          <ScreenHeader ref="hdrRef" if="{show_hdr}" right_top="{bone_text}" />
          <Button ref="tabBtn" class="tab-btn {tab_class}" text="Tab" width="100px" height="30px" />
          <Label ref="statusLbl" text="Status" text-color="{status_color}" width="{status_w}" height="20px" />
          <PillBadge ref="pillRef" if="{badge ~= ''}" badge="{badge}" />
          <Label ref="wrappedLbl" wrap="true" font="default-20"
                 text="Alpha Beta Gamma Delta Epsilon Zeta Eta Theta" />
        </Column>
      </Canvas>
    </OXML>
  )";

  lua["test_xml"] = xml;
  lua.script(R"(
    state = ui.observable({
      card_bg = "#102030",
      card_border = "#304050",
      tab_class = "",
      status_color = "#00FF00",
      status_w = "120px",
      badge = "",
      show_hdr = true,
      bone_text = "10 BONES"
    })
    fview = ui.mount(test_xml, {
      context = state,
      styles = {
        [[
          .tab-btn {
            background-color: #202030;
            border-color: #404050;
            color: #AAAAAA;
          }
          .tab-btn.active {
            background-color: #FFD166;
            border-color: #FFFFFF;
            color: #1A162B;
          }
        ]]
      }
    })
  )");

  // Attach a non-UI helper/controller entity (no UI components) to fview.root
  sol::table fview = lua.get<sol::table>("fview");
  const Entity rootEnt = fview.get<Entity>("root");
  const Entity helperScriptEnt = registry.CreateEntity();
  registry.SetParent(helperScriptEnt, rootEnt);

  registry.Update(0.016f);
  registry.ValidateInvariants();

  sol::table refs = fview.get<sol::table>("refs");
  auto refEnt = [&](const char* id) -> Entity { return refs.get<sol::table>(id).get<Entity>("entity"); };
  auto callRefBool = [&](const char* id, const char* fn) -> bool {
    sol::table h = refs.get<sol::table>(id);
    return h.get<sol::protected_function>(fn)(h).get<bool>();
  };

  // Bug 1 check: helperScriptEnt must not steal 1fr or break justify="center" on rootCanvas
  Check(!registry.HasComponent<UIRectComponent>(helperScriptEnt),
        "Non-UI entity parented to Canvas does not receive UIRectComponent");
  const Entity cardEnt = refEnt("card");
  const auto& cardRect = registry.GetComponent<UIRectComponent>(cardEnt);
  Check(cardRect.top > 100.0f, "Card remains vertically centered on Canvas despite non-UI child entity");

  // Bug 2 check: ref and if="{badge ~= ''}" on custom widget <PillBadge>
  const sol::object pillRefObj = refs.get<sol::object>("pillRef");
  Check(pillRefObj.valid() && pillRefObj != sol::lua_nil, "ref='pillRef' registered on custom widget tag");
  if (pillRefObj.valid() && pillRefObj != sol::lua_nil) {
    Check(!callRefBool("pillRef", "is_visible"), "PillBadge hidden when badge == ''");
  }

  // Bug 4 check: initial dynamic class & inline style bindings, then reactive update outside each
  const Entity tabBtnEnt = refEnt("tabBtn");
  const Entity statusLblEnt = refEnt("statusLbl");
  CheckEq(registry.GetComponent<SquarePrimitiveComponent>(tabBtnEnt).color.r, static_cast<uint8_t>(0x20),
          "tabBtn initial background R from .tab-btn");
  CheckEq(registry.GetComponent<TextLabelComponent>(statusLblEnt).color.g, static_cast<uint8_t>(0xFF),
          "statusLbl initial text-color G == 0xFF");
  CheckEq(registry.GetComponent<UIRectComponent>(statusLblEnt).Width(), 120.0f, "statusLbl initial width == 120px");

  // Bug 5 check: wrappedLbl inside 240px card (20px horizontal padding -> 220px content width)
  // "Alpha Beta Gamma Delta Epsilon Zeta Eta Theta" is 45 chars; at default-20 (11px/char = 495px unwrapped),
  // wrapping at 220px produces multiple lines (> 20px height).
  const Entity wrappedLblEnt = refEnt("wrappedLbl");
  const auto& wrappedRect = registry.GetComponent<UIRectComponent>(wrappedLblEnt);
  Check(wrappedRect.Height() >= 40.0f, "Wrapped Label measures multi-line height (>= 40px)");

  // Mutate observable state to verify reactivity for Bug 2, Bug 3, and Bug 4
  lua.script(R"(
    state.tab_class = "active"
    state.card_bg = "#AA1122"
    state.card_border = "#BB3344"
    state.status_color = "#FF0055"
    state.status_w = "180px"
    state.badge = "NEW"
    state.bone_text = "99 BONES"
    state.show_hdr = false
  )");
  registry.Update(0.016f);

  const sol::object hdrRefObj = refs.get<sol::object>("hdrRef");
  Check(hdrRefObj.valid() && hdrRefObj != sol::lua_nil, "ref='hdrRef' registered on <Use> tag");
  if (hdrRefObj.valid() && hdrRefObj != sol::lua_nil) {
    Check(!callRefBool("hdrRef", "is_visible"), "<Use> ScreenHeader hidden when state.show_hdr mutates to false");
    const Entity hdrEnt = refEnt("hdrRef");
    const auto hdrChildren = registry.GetChildren(hdrEnt);
    if (!hdrChildren.empty()) {
      CheckEq(registry.GetComponent<TextLabelComponent>(hdrChildren[0]).text, std::string("99 BONES"),
              "<Use> ScreenHeader <Param name='right_top'> updated reactively to '99 BONES'");
    }
  }

  if (pillRefObj.valid() && pillRefObj != sol::lua_nil) {
    Check(callRefBool("pillRef", "is_visible"), "PillBadge becomes visible when state.badge mutates to 'NEW'");
    const Entity pillEnt = refEnt("pillRef");
    const auto pillChildren = registry.GetChildren(pillEnt);
    if (!pillChildren.empty()) {
      CheckEq(registry.GetComponent<TextLabelComponent>(pillChildren[0]).text, std::string("NEW"),
              "PillBadge internal template label updated reactively to 'NEW'");
    }
  }
  CheckEq(registry.GetComponent<SquarePrimitiveComponent>(tabBtnEnt).color.r, static_cast<uint8_t>(0xFF),
          "tabBtn reactive class='tab-btn {tab_class}' updates background R to 0xFF (.active)");
  CheckEq(registry.GetComponent<SquarePrimitiveComponent>(cardEnt).color.r, static_cast<uint8_t>(0xAA),
          "card reactive background-color='{card_bg}' updates R to 0xAA");
  CheckEq(registry.GetComponent<SquarePrimitiveComponent>(cardEnt).borderColor.r, static_cast<uint8_t>(0xBB),
          "card reactive border-color='{card_border}' updates R to 0xBB");
  CheckEq(registry.GetComponent<TextLabelComponent>(statusLblEnt).color.r, static_cast<uint8_t>(0xFF),
          "statusLbl reactive text-color='{status_color}' updates R to 0xFF");
  CheckEq(registry.GetComponent<TextLabelComponent>(statusLblEnt).color.g, static_cast<uint8_t>(0x00),
          "statusLbl reactive text-color='{status_color}' updates G to 0x00");
  CheckEq(registry.GetComponent<UIRectComponent>(statusLblEnt).Width(), 180.0f,
          "statusLbl reactive width='{status_w}' updates width to 180px");

  lua.script("fview:unmount()");
}

struct AudioListener {
  std::vector<std::string> clips{};
  void OnAudioPlay(const AudioPlayEvent& ev) { clips.push_back(ev.clipId); }
};

void TestQ1DebugWireframeAndAudioHooks() {
  std::cout << "[q1] Slice 1 (ui.debug_draw wireframe overlay) and Slice 2 (sound-hover/click/focus audio hooks)\n";
  sol::state lua;
  Registry registry;
  GameConfig cfg{};
  cfg.windowWidth = 800;
  cfg.windowHeight = 600;
  registry.Set<GameConfig>(cfg);
  registry.Set<RenderQueue>(RenderQueue(128));
  auto eventBus = std::make_unique<EventBus>();
  auto& btnSys = registry.Set<UIButtonSystem>(UIButtonSystem());
  btnSys.Init(&registry, eventBus);
  registry.RegisterBulkSystem(UILayoutSystem());
  registry.RegisterBulkSystem(RenderUIPrimitiveSystem());

  AudioListener audioListener;
  auto sub = eventBus->SubscribeEvent<AudioListener, AudioPlayEvent>(&audioListener, &AudioListener::OnAudioPlay);

  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);
  UIRuntime uiRuntime(&lua, &registry, nullptr);
  sol::table uiTbl = lua.create_table();
  uiRuntime.InstallLuaFunctions(uiTbl);
  lua["ui"] = uiTbl;

  const char* xml = R"(
    <OXML>
      <Canvas width="800px" height="600px" base-layer="2">
        <Row width="420px" height="100px" gap="10">
          <Button ref="btn1" text="One" width="120px" height="40px" sound-focus="sfx_focus_attr" />
          <Button ref="btn2" text="Two" width="120px" height="40px" />
          <Button ref="btnSilent" class="btn-silent" text="Mute" width="120px" height="40px" sound-hover="none" />
        </Row>
      </Canvas>
    </OXML>
  )";

  lua["q1_xml"] = xml;
  lua.script(R"(
    q1_view = ui.mount(q1_xml, {
      styles = {
        [[
          Button {
            sound-hover: "sfx_hover_oss";
            sound-click: "sfx_click_oss";
          }
          Button:focus {
            sound: "sfx_focus_oss";
          }
          .btn-silent {
            sound-click: none;
          }
        ]]
      }
    })
  )");

  // Verify static audio ref collection for -m bake
  const OxmlParseResult parsed = OxmlParser::Parse(xml);
  const OxmlAssetRefs refs = OxmlParser::CollectStaticAssetRefs(parsed.document);
  CheckEq(refs.audioIds.size(), static_cast<size_t>(1), "CollectStaticAssetRefs captures static sound-* attribute");
  CheckEq(refs.audioIds[0], std::string("sfx_focus_attr"), "Captured audio ref matches sfx_focus_attr");

  // Run layout + primitive render with debug_draw disabled first
  registry.Get<RenderQueue>().Clear();
  registry.Update(0.016f);
  const size_t normalCmdCount = registry.Get<RenderQueue>().Size();
  Check(normalCmdCount > 0, "Normal UI pass emits button primitives");

  // Enable ui.debug_draw(true) and verify wireframe borders emitted at layer >= 1000
  lua.script("dbg_on = ui.debug_draw(true)");
  Check(lua.get<bool>("dbg_on"), "ui.debug_draw(true) returns true");
  registry.Get<RenderQueue>().Clear();
  registry.Update(0.016f);
  const size_t debugCmdCount = registry.Get<RenderQueue>().Size();
  Check(debugCmdCount > normalCmdCount, "ui.debug_draw(true) emits additional wireframe border commands");

  // Toggle ui.debug_draw() with no args -> false
  lua.script("dbg_off = ui.debug_draw()");
  Check(!lua.get<bool>("dbg_off"), "ui.debug_draw() toggles back to false");

  // Test Slice 2 audio events: hover enter on btn1 (at 60, 20)
  SDL_MouseButtonEvent moveEv{};
  moveEv.type = SDL_EVENT_MOUSE_MOTION;
  moveEv.x = 60.0f;
  moveEv.y = 20.0f;
  eventBus->EmitEvent<MouseInputEvent>(moveEv);
  CheckEq(audioListener.clips.size(), static_cast<size_t>(1), "Hover enter emits 1 AudioPlayEvent");
  if (!audioListener.clips.empty()) {
    CheckEq(audioListener.clips.back(), std::string("sfx_hover_oss"), "Hover sound resolved from .oss Button rule");
  }

  // Moving within the same button must NOT re-trigger hover sound
  moveEv.x = 65.0f;
  eventBus->EmitEvent<MouseInputEvent>(moveEv);
  CheckEq(audioListener.clips.size(), static_cast<size_t>(1), "Staying hovered does not re-emit hover sound");

  // Clicking btn1 sets focus (sfx_focus_attr) and triggers click (sfx_click_oss)
  SDL_MouseButtonEvent clickEv{};
  clickEv.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
  clickEv.button = 1;
  clickEv.x = 65.0f;
  clickEv.y = 20.0f;
  eventBus->EmitEvent<MouseInputEvent>(clickEv);
  CheckEq(audioListener.clips.size(), static_cast<size_t>(3), "Click emits focus sound + click sound");
  if (audioListener.clips.size() >= 3) {
    CheckEq(audioListener.clips[1], std::string("sfx_focus_attr"), "Focus sound resolved from inline sound-focus attr");
    CheckEq(audioListener.clips[2], std::string("sfx_click_oss"), "Click sound resolved from .oss sound-click");
  }

  // Tab to btn2 -> emits sfx_focus_oss from Button:focus pseudo-rule
  eventBus->EmitEvent<KeyInputEvent>(SDLK_TAB, static_cast<SDL_Keymod>(SDL_KMOD_NONE), true);
  CheckEq(audioListener.clips.size(), static_cast<size_t>(4), "Tab focus change to btn2 emits focus sound");
  if (audioListener.clips.size() >= 4) {
    CheckEq(audioListener.clips[3], std::string("sfx_focus_oss"), "btn2 focus sound resolved from Button:focus rule");
  }

  // Verify sound-click: none and sound-hover="none" suppress Button click/hover audio without polluting audioIds.
  lua.script("q1_silent_ent = q1_view.refs.btnSilent.entity");
  const Entity silentEnt = lua.get<Entity>("q1_silent_ent");
  const auto& silentBtn = registry.GetComponent<UIButtonComponent>(silentEnt);
  Check(silentBtn.clickSound.empty(), "sound-click: none clears clickSound");
  Check(silentBtn.hoverSound.empty(), "sound-hover=\"none\" clears hoverSound");
  const size_t beforeSilentCount = audioListener.clips.size();
  SDL_MouseButtonEvent silentClick{};
  silentClick.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
  silentClick.button = 1;
  silentClick.x = 300.0f;
  silentClick.y = 20.0f;
  eventBus->EmitEvent<MouseInputEvent>(silentClick);
  // First click moves focus from btn2 -> btnSilent (emitting only Button:focus sound, no click/hover sound).
  CheckEq(audioListener.clips.size(), beforeSilentCount + 1,
          "First click on .btn-silent emits only focus sound (no hover/click)");
  if (!audioListener.clips.empty()) {
    CheckEq(audioListener.clips.back(), std::string("sfx_focus_oss"),
            "First click on .btn-silent only emitted Button:focus sound");
  }
  eventBus->EmitEvent<MouseInputEvent>(silentClick);
  CheckEq(audioListener.clips.size(), beforeSilentCount + 1,
          "Second click on focused .btn-silent emits no AudioPlayEvent");

  lua.script("q1_view:unmount()");
}

void TestQ1GridAndFlexWrapAndSlots() {
  std::cout << "[q1] Slice 3 (<Grid columns> & flex-wrap) and Slice 4 (named <Slot> + caller scope in each)\n";
  sol::state lua;
  Registry registry;
  GameConfig cfg{};
  cfg.windowWidth = 800;
  cfg.windowHeight = 600;
  registry.Set<GameConfig>(cfg);
  registry.RegisterBulkSystem(UILayoutSystem());

  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);
  UIRuntime uiRuntime(&lua, &registry, nullptr);
  sol::table uiTbl = lua.create_table();
  uiRuntime.InstallLuaFunctions(uiTbl);
  lua["ui"] = uiTbl;

  const char* xml = R"(
    <OXML>
      <Use name="ItemSlotCard" src="&lt;OXML&gt;&lt;Param name='frame_title' default='Slot' /&gt;&lt;Column width='100%' height='50px'&gt;&lt;Slot name='header'&gt;&lt;Label text='{frame_title}' height='16px' /&gt;&lt;/Slot&gt;&lt;Slot /&gt;&lt;/Column&gt;&lt;/OXML&gt;" />
      <Canvas width="800px" height="600px">
        <Column width="400px" height="auto" gap="12">
          <Grid ref="invGrid" columns="3" gap="10" cross-gap="8" width="320px" height="auto">
            <ItemSlotCard each="item, idx in {items}">
              <Label text="{item.name} #{idx}" height="20px" />
            </ItemSlotCard>
          </Grid>
          <Row ref="tagCloud" wrap="true" gap="6" cross-gap="4" width="180px" height="auto">
            <Box width="80px" height="24px" />
            <Box width="80px" height="24px" />
            <Box width="80px" height="24px" />
          </Row>
          <ItemSlotCard ref="customHeaderCard" frame_title="IgnoredDefault">
            <Label slot="header" ref="customHdrLbl" text="Custom Header!" height="16px" />
            <Label ref="customBodyLbl" text="Custom Body!" height="20px" />
          </ItemSlotCard>
        </Column>
      </Canvas>
    </OXML>
  )";

  lua["grid_xml"] = xml;
  lua.script(R"(
    gstate = ui.observable({
      items = {
        { name = "Sword" },
        { name = "Shield" },
        { name = "Potion" },
        { name = "Bow" },
        { name = "Ring" },
        { name = "Helm" }
      }
    })
    gview = ui.mount(grid_xml, { context = gstate })
  )");

  registry.Update(0.016f);
  registry.ValidateInvariants();

  sol::table gview = lua.get<sol::table>("gview");
  sol::table refs = gview.get<sol::table>("refs");
  auto refEnt = [&](const char* id) -> Entity { return refs.get<sol::table>(id).get<Entity>("entity"); };

  // 1. Verify <Grid columns="3" gap="10" cross-gap="8" width="320px"> with 6 items (50px tall each)
  // Cell width = (320 - 2*10) / 3 = 100px.
  // Row 0 at top=0..50, Row 1 at top=58..108. Auto height of invGrid = 50 + 8 + 50 = 108px.
  const Entity gridEnt = refEnt("invGrid");
  const auto& gridRect = registry.GetComponent<UIRectComponent>(gridEnt);
  CheckEq(gridRect.Width(), 320.0f, "Grid width == 320px");
  CheckEq(gridRect.Height(), 108.0f, "Grid auto height == 2 rows * 50px + 8px cross-gap = 108px");

  const auto gridChildren = registry.GetChildren(gridEnt);
  CheckEq(gridChildren.size(), static_cast<size_t>(6), "Grid spawned 6 ItemSlotCard children");
  if (gridChildren.size() == 6) {
    const auto& c0 = registry.GetComponent<UIRectComponent>(gridChildren[0]);
    const auto& c1 = registry.GetComponent<UIRectComponent>(gridChildren[1]);
    const auto& c2 = registry.GetComponent<UIRectComponent>(gridChildren[2]);
    const auto& c3 = registry.GetComponent<UIRectComponent>(gridChildren[3]);
    CheckEq(c0.left, 0.0f, "Grid item 0 col 0 left == 0");
    CheckEq(c0.Width(), 100.0f, "Grid item 0 width == 100px");
    CheckEq(c1.left, 110.0f, "Grid item 1 col 1 left == 110");
    CheckEq(c2.left, 220.0f, "Grid item 2 col 2 left == 220");
    CheckEq(c3.left, 0.0f, "Grid item 3 wraps to col 0 on row 1");
    CheckEq(c3.top, 58.0f, "Grid item 3 row 1 top == 50 + 8 = 58");

    // Verify Slice 4: inside ItemSlotCard, child[0] is default fallback <Slot name='header'> ("Slot")
    // and child[1] is projected <Slot /> body evaluated against caller repeater scope ("{item.name} #{idx}")
    const auto card0Kids = registry.GetChildren(gridChildren[0]);
    CheckEq(card0Kids.size(), static_cast<size_t>(2), "ItemSlotCard has fallback header + projected body child");
    if (card0Kids.size() == 2) {
      CheckEq(registry.GetComponent<TextLabelComponent>(card0Kids[0]).text, std::string("Slot"),
              "Unfilled named <Slot name='header'> renders its default fallback child");
      CheckEq(registry.GetComponent<TextLabelComponent>(card0Kids[1]).text, std::string("Sword #1"),
              "Projected <Slot /> child resolves caller repeater scope variables {item.name} and {idx}");
    }
    const auto card5Kids = registry.GetChildren(gridChildren[5]);
    if (card5Kids.size() == 2) {
      CheckEq(registry.GetComponent<TextLabelComponent>(card5Kids[1]).text, std::string("Helm #6"),
              "6th projected <Slot /> child resolves 'Helm #6'");
    }
  }

  // 2. Verify <Row wrap="true" gap="6" cross-gap="4" width="180px"> with three 80px boxes:
  // Line 0 fits 2 boxes (80 + 6 + 80 = 166 <= 180), 3rd box wraps to Line 1 (top = 24 + 4 = 28).
  const Entity cloudEnt = refEnt("tagCloud");
  const auto& cloudRect = registry.GetComponent<UIRectComponent>(cloudEnt);
  CheckEq(cloudRect.Height(), 52.0f, "Wrapped Row auto height == 24 + 4 + 24 = 52px");
  const auto cloudKids = registry.GetChildren(cloudEnt);
  if (cloudKids.size() == 3) {
    const float cloudTop = cloudRect.top;
    CheckEq(registry.GetComponent<UIRectComponent>(cloudKids[0]).top - cloudTop, 0.0f, "Box 0 on line 0");
    CheckEq(registry.GetComponent<UIRectComponent>(cloudKids[1]).left, 86.0f, "Box 1 at 80 + 6 = 86");
    CheckEq(registry.GetComponent<UIRectComponent>(cloudKids[2]).left, 0.0f, "Box 2 wraps to left = 0");
    CheckEq(registry.GetComponent<UIRectComponent>(cloudKids[2]).top - cloudTop, 28.0f, "Box 2 wraps to top = 28");
  }

  // 3. Verify named slot override on customHeaderCard (<Label slot="header">)
  const Entity customCardEnt = refEnt("customHeaderCard");
  const auto customCardKids = registry.GetChildren(customCardEnt);
  CheckEq(customCardKids.size(), static_cast<size_t>(2), "customHeaderCard has 2 children (named header + default)");
  if (customCardKids.size() == 2) {
    CheckEq(registry.GetComponent<TextLabelComponent>(customCardKids[0]).text, std::string("Custom Header!"),
            "slot='header' child overrides <Slot name='header'> fallback");
    CheckEq(registry.GetComponent<TextLabelComponent>(customCardKids[1]).text, std::string("Custom Body!"),
            "Unnamed child projects into default <Slot />");
  }

  lua.script("gview:unmount()");
}

void TestSceneClearAndMenuLifecycleNoDoubleBlam() {
  Logger::Init();
  sol::state lua;
  Registry registry;
  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);

  UIRuntime uiRuntime(&lua, &registry, nullptr);
  sol::table uiTbl = lua.create_table();
  uiRuntime.InstallLuaFunctions(uiTbl);
  lua["ui"] = uiTbl;

  lua.script(R"(
    menu_view = ui.mount([[
      <OXML>
        <Canvas base-layer="10" justify="center" align="center">
          <Column width="560px" gap="14px">
            <Label text="Title" />
            <Label text="Subtitle" />
            <Column width="340px" gap="12px">
              <Button id="embark-btn" text="Embark" />
              <Button id="settings-btn" text="Settings" />
              <Button id="exit-btn" text="Quit" />
            </Column>
          </Column>
        </Canvas>
      </OXML>
    ]])
  )");

  Check(lua.script("return menu_view:is_mounted()").get<bool>(), "Menu view is mounted initially");
  Check(registry.GetUserEntityCount() > 1, "Menu view spawned parent-child hierarchy");

  Logger::ClearHistory();
  registry.ClearUserEntities();

  bool foundBlamWarning = false;
  for (const std::string& entry : Logger::GetHistory()) {
    if (entry.find("to blam") != std::string::npos) {
      foundBlamWarning = true;
      break;
    }
  }
  Check(!foundBlamWarning, "ClearUserEntities on mounted UI hierarchy emits zero double-blam warnings");
  CheckEq(registry.GetUserEntityCount(), static_cast<uint64_t>(0), "All user entities cleared cleanly");
  Check(!lua.script("return menu_view:is_mounted()").get<bool>(),
        "menu_view:is_mounted() returns false after scene ClearUserEntities()");

  // Also verify closing a modal via key shortcut inside UIButtonSystem::OnKeyInput when multiple buttons share a chunk.
  auto eventBus = std::make_unique<EventBus>();
  auto& btnSys = registry.Set<UIButtonSystem>(UIButtonSystem{});
  btnSys.Init(&registry, eventBus);

  lua.script(R"(
    modal_ctrl = {
      on_close = function(self)
        if modal_view and modal_view:is_mounted() then
          modal_view:unmount()
        end
      end
    }
    modal_view = ui.mount([[
      <OXML>
        <Canvas base-layer="20">
          <Column width="400px" gap="10px">
            <Button text="Close 1" key="escape" on-click="on_close" />
            <Button text="Close 2" key="escape" on-click="on_close" />
            <Button text="Other" key="space" />
          </Column>
        </Canvas>
      </OXML>
    ]], { controller = modal_ctrl })
  )");

  Check(lua.script("return modal_view:is_mounted()").get<bool>(), "Modal view mounted before Escape key");
  Logger::ClearHistory();
  eventBus->EmitEvent<KeyInputEvent>(SDLK_ESCAPE, static_cast<SDL_Keymod>(SDL_KMOD_NONE), true);

  bool foundModalBlamWarning = false;
  for (const std::string& entry : Logger::GetHistory()) {
    if (entry.find("to blam") != std::string::npos) {
      foundModalBlamWarning = true;
      break;
    }
  }
  Check(!foundModalBlamWarning, "Unmounting modal from OnKeyInput emits zero double-blam warnings");
  Check(!lua.script("return modal_view:is_mounted()").get<bool>(), "Modal view unmounted on Escape key");
  CheckEq(registry.GetUserEntityCount(), static_cast<uint64_t>(0), "Modal entities despawned cleanly");
}

void TestTextOutlineAndShadowRenderQueueEmission() {
  std::cout << "[text-fx] RenderTextSystem::EmitShadowIfAny and EmitOutlineIfAny queue commands & clamp radius\n";
  RenderQueue rq(64);
  TextLabelComponent lbl({0.0f, 0.0f}, 3, "Combo x5", "default-16");
  lbl.shadowOffset = {2.0f, 3.0f};
  lbl.shadowColor = {10, 20, 30, 128};
  lbl.outlineWidth = 1.0f;
  lbl.outlineColor = {0, 0, 0, 255};
  const octarine::Color activeColor{255, 255, 255, 128};

  RenderTextSystem::EmitShadowIfAny(rq, lbl, activeColor, nullptr, 3, 10.0f, 100.0f, 200.0f, 50.0f, 20.0f, 2.0f, 7);
  CheckEq(rq.Size(), static_cast<size_t>(1), "Shadow emits 1 TextCommand");
  const auto& shadowCmd = rq.begin()->payload.text;
  CheckEq(shadowCmd.destRect.x, 104.0f, "Shadow destRect.x scaled by 2.0f (100 + 2*2)");
  CheckEq(shadowCmd.destRect.y, 206.0f, "Shadow destRect.y scaled by 2.0f (200 + 3*2)");
  CheckEq(shadowCmd.colorMod.a, static_cast<Uint8>((128 * 128) / 255), "Shadow alpha modulated by activeTextColor.a");
  CheckEq(rq.begin()->clipId, static_cast<uint8_t>(7), "Shadow preserves clipId");

  rq.Clear();
  lbl.outlineWidth = 8.0f;  // Exceeds 4.0f cap; must clamp ring count to 4 and outer ring radius to 4.0f * scale
  RenderTextSystem::EmitOutlineIfAny(rq, lbl, activeColor, nullptr, 3, 10.0f, 100.0f, 200.0f, 50.0f, 20.0f, 2.0f, 5);
  CheckEq(rq.Size(), static_cast<size_t>(32), "Clamped 4-ring outline emits 4 * 8 = 32 TextCommands");
  const auto lastIt = rq.begin() + 31;
  // Last direction is (+1, +1) on ring 4 with clampedWidth=4.0f and scale=2.0f -> offset +8.0f
  CheckEq(lastIt->payload.text.destRect.x, 108.0f, "Outer ring x clamped to 4.0f * scale (100 + 8)");
  CheckEq(lastIt->payload.text.destRect.y, 208.0f, "Outer ring y clamped to 4.0f * scale (200 + 8)");
  CheckEq(lastIt->clipId, static_cast<uint8_t>(5), "Outline preserves clipId");
}

void TestTextOutlineAndShadowOxmlAndLuaBindings() {
  std::cout << "[text-fx] OXML/OSS shadow & outline, dynamic bindings, ref:set_outline, and LuaBinding\n";
  sol::state lua;
  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<RenderQueue>(RenderQueue(64));
  registry.RegisterBulkSystem(UILayoutSystem());

  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);
  LuaBinding<TextLabelComponent>::bindUsertype(lua);

  UIRuntime uiRuntime(&lua, &registry, nullptr);
  sol::table uiTbl = lua.create_table();
  uiRuntime.InstallLuaFunctions(uiTbl);
  lua["ui"] = uiTbl;

  lua.script(R"(
    fx_state = ui.observable({
      out_col = "#112233",
      out_w = "2px"
    })
    fx_view = ui.mount([[
      <OXML>
        <Canvas base-layer="1">
          <Label ref="Banner" text="VICTORY" shadow-color="#000000c8" shadow-offset="2px 4px"
                 outline-color="{out_col}" outline-width="{out_w}" />
        </Canvas>
      </OXML>
    ]], { context = fx_state })
  )");

  registry.Update(0.016f);
  registry.ValidateInvariants();

  const Entity bannerEnt =
      lua.get<sol::table>("fx_view").get<sol::table>("refs").get<sol::table>("Banner").get<Entity>("entity");
  const auto& lbl = registry.GetComponent<TextLabelComponent>(bannerEnt);
  CheckEq(lbl.shadowOffset.x, 2.0f, "OXML shadow-offset x == 2.0f");
  CheckEq(lbl.shadowOffset.y, 4.0f, "OXML shadow-offset y == 4.0f");
  CheckEq(lbl.shadowColor.a, static_cast<uint8_t>(200), "OXML shadow-color alpha == 200");
  CheckEq(lbl.outlineColor.r, static_cast<uint8_t>(0x11), "Dynamic {out_col} evaluated r == 0x11");
  CheckEq(lbl.outlineColor.g, static_cast<uint8_t>(0x22), "Dynamic {out_col} evaluated g == 0x22");
  CheckEq(lbl.outlineColor.b, static_cast<uint8_t>(0x33), "Dynamic {out_col} evaluated b == 0x33");
  CheckEq(lbl.outlineWidth, 2.0f, "Dynamic {out_w} evaluated outlineWidth == 2.0f");

  // Update dynamic binding to disable outline, then use ref:set_outline
  lua.script(R"(
    fx_state.out_w = "none"
  )");
  CheckEq(lbl.outlineWidth, 0.0f, "Dynamic outline-width='none' resets outlineWidth to 0");

  lua.script(R"(
    fx_view.refs.Banner:set_outline("#ff0044", 3.0)
  )");
  CheckEq(lbl.outlineColor.r, static_cast<uint8_t>(0xff), "ref:set_outline('#ff0044', 3.0) sets r");
  CheckEq(lbl.outlineWidth, 3.0f, "ref:set_outline('#ff0044', 3.0) sets width 3.0");

  // Calling set_outline with color only preserves existing positive outlineWidth (3.0f)
  lua.script(R"(
    fx_view.refs.Banner:set_outline({ r = 10, g = 20, b = 30, a = 255 })
  )");
  CheckEq(lbl.outlineColor.g, static_cast<uint8_t>(20), "ref:set_outline(table) updates color");
  CheckEq(lbl.outlineWidth, 3.0f, "ref:set_outline(color) without width preserves existing width 3.0f");

  // Transparent color without explicit width disables outline
  lua.script(R"(
    fx_view.refs.Banner:set_outline("transparent")
  )");
  CheckEq(lbl.outlineWidth, 0.0f, "ref:set_outline('transparent') resets outlineWidth to 0");

  lua.script("fx_view:unmount()");
}

void TestPointerEventsStopBlocksHoverClickAndWheel() {
  std::cout << "[inert-pointer] pointer-events: stop blocks hover, click, and wheel on lower layers\n";
  sol::state lua;
  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<RenderQueue>(RenderQueue(64));
  registry.RegisterBulkSystem(UILayoutSystem());

  auto eventBus = std::make_unique<EventBus>();
  auto& btnSys = registry.Set<UIButtonSystem>(UIButtonSystem{});
  btnSys.Init(&registry, eventBus);

  AudioListener audioListener;
  auto audioSub = eventBus->SubscribeEvent<AudioListener, AudioPlayEvent>(&audioListener, &AudioListener::OnAudioPlay);

  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);

  UIRuntime uiRuntime(&lua, &registry, nullptr);
  sol::table uiTbl = lua.create_table();
  uiRuntime.InstallLuaFunctions(uiTbl);
  lua["ui"] = uiTbl;

  lua.script(R"(
    bg_clicks = 0
    bg_ctrl = { on_bg = function(self) bg_clicks = bg_clicks + 1 end }
    bg_view = ui.mount([[
      <OXML>
        <Canvas base-layer="10" width="800px" height="600px">
          <Button ref="BgBtn" width="200px" height="60px" text="Embark" on-click="on_bg"
                  sound-hover="sfx_ui_hover" sound-click="sfx_ui_click" />
          <ScrollView ref="BgScroll" width="200px" height="100px" wheel-step="25">
            <Panel width="200px" height="400px" />
          </ScrollView>
        </Canvas>
      </OXML>
    ]], { controller = bg_ctrl })

    modal_view = ui.mount([[
      <OXML>
        <Canvas base-layer="20" width="800px" height="600px">
          <Panel ref="Scrim" width="800px" height="600px" pointer-events="stop">
            <Button ref="ModalBtn" width="120px" height="40px" text="Close" />
          </Panel>
        </Canvas>
      </OXML>
    ]])
  )");

  registry.Update(0.016f);
  registry.ValidateInvariants();

  const Entity bgBtnEnt =
      lua.get<sol::table>("bg_view").get<sol::table>("refs").get<sol::table>("BgBtn").get<Entity>("entity");
  const Entity bgScrollEnt =
      lua.get<sol::table>("bg_view").get<sol::table>("refs").get<sol::table>("BgScroll").get<Entity>("entity");
  const Entity scrimEnt =
      lua.get<sol::table>("modal_view").get<sol::table>("refs").get<sol::table>("Scrim").get<Entity>("entity");

  Check(registry.GetComponent<UIRectComponent>(scrimEnt).blocksPointer,
        "pointer-events='stop' sets UIRectComponent::blocksPointer = true");

  // Even before bg_view:set_inert(true), pointer-events="stop" on Scrim (layer 20) blocks mouse hover/click/wheel
  // over empty modal space (e.g. x=150, y=50 is inside BgBtn [0..200, 0..60] but outside ModalBtn [0..120, 0..40]).
  SDL_MouseButtonEvent moveOverCoveredBg{};
  moveOverCoveredBg.type = SDL_EVENT_MOUSE_MOTION;
  moveOverCoveredBg.x = 150.0f;
  moveOverCoveredBg.y = 50.0f;
  eventBus->EmitEvent<MouseInputEvent>(moveOverCoveredBg);

  Check(!registry.GetComponent<UIButtonComponent>(bgBtnEnt).isHovered,
        "pointer-events='stop' blocks hover on lower-layer button");
  CheckEq(audioListener.clips.size(), static_cast<size_t>(0),
          "Zero hover sounds emitted when hovering over scrim-covered background button");

  SDL_MouseButtonEvent clickOverCoveredBg{};
  clickOverCoveredBg.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
  clickOverCoveredBg.button = 1;
  clickOverCoveredBg.x = 150.0f;
  clickOverCoveredBg.y = 50.0f;
  eventBus->EmitEvent<MouseInputEvent>(clickOverCoveredBg);
  CheckEq(lua.get<int>("bg_clicks"), 0, "pointer-events='stop' blocks click on lower-layer button");

  // Mouse wheel over covered scroll view (x=100, y=100) is also blocked by Scrim at layer 20
  SDL_MouseButtonEvent moveOverScroll{};
  moveOverScroll.type = SDL_EVENT_MOUSE_MOTION;
  moveOverScroll.x = 100.0f;
  moveOverScroll.y = 100.0f;
  eventBus->EmitEvent<MouseInputEvent>(moveOverScroll);
  eventBus->EmitEvent<MouseWheelEvent>(0.0f, -1.0f);
  CheckEq(registry.GetComponent<UIScrollComponent>(bgScrollEnt).scrollY, 0.0f,
          "pointer-events='stop' blocks mouse wheel on lower-layer ScrollView");

  lua.script("modal_view:unmount(); bg_view:unmount()");
}

void TestViewSetInertSuspendsInputAndPreservesVisuals() {
  std::cout << "[inert-pointer] view:set_inert(bool) & ref:set_inert(bool) suspend key/focus/nav without :disabled "
               "visuals\n";
  sol::state lua;
  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<RenderQueue>(RenderQueue(64));
  registry.RegisterBulkSystem(UILayoutSystem());

  auto eventBus = std::make_unique<EventBus>();
  auto& btnSys = registry.Set<UIButtonSystem>(UIButtonSystem{});
  btnSys.Init(&registry, eventBus);

  AudioListener audioListener;
  auto audioSub = eventBus->SubscribeEvent<AudioListener, AudioPlayEvent>(&audioListener, &AudioListener::OnAudioPlay);

  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);

  UIRuntime uiRuntime(&lua, &registry, nullptr);
  sol::table uiTbl = lua.create_table();
  uiRuntime.InstallLuaFunctions(uiTbl);
  lua["ui"] = uiTbl;

  lua.script(R"(
    bg_clicks = 0
    modal_clicks = 0
    bg_ctrl = { on_bg = function(self) bg_clicks = bg_clicks + 1 end }
    modal_ctrl = { on_modal = function(self) modal_clicks = modal_clicks + 1 end }
    bg_view = ui.mount([[
      <OXML>
        <Canvas base-layer="10" width="800px" height="600px">
          <Panel ref="BgContainer" width="200px" height="60px">
            <Button ref="BgBtn" width="200px" height="60px" text="Embark" key="escape" on-click="on_bg"
                    sound-click="sfx_ui_click" />
          </Panel>
        </Canvas>
      </OXML>
    ]], { controller = bg_ctrl })

    modal_view = ui.mount([[
      <OXML>
        <Canvas base-layer="20" width="800px" height="600px">
          <Button ref="ModalBtn" width="120px" height="40px" text="Close" key="escape" on-click="on_modal"
                  sound-click="sfx_ui_click" />
        </Canvas>
      </OXML>
    ]], { controller = modal_ctrl })
  )");

  registry.Update(0.016f);

  const Entity bgBtnEnt =
      lua.get<sol::table>("bg_view").get<sol::table>("refs").get<sol::table>("BgBtn").get<Entity>("entity");
  const Entity modalBtnEnt =
      lua.get<sol::table>("modal_view").get<sol::table>("refs").get<sol::table>("ModalBtn").get<Entity>("entity");

  btnSys.SetFocus(bgBtnEnt);
  Check(registry.GetComponent<UIFocusComponent>(bgBtnEnt).isFocused, "BgBtn focused before set_inert(true)");

  // Verify container ref:set_inert(true) / ref:is_inert() round-trip and persistence across refresh()
  lua.script("bg_view.refs.BgContainer:set_inert(true); bg_view:refresh()");
  Check(lua.script("return bg_view.refs.BgContainer:is_inert()").get<bool>(),
        "Container ref:is_inert() returns true after ref:set_inert(true)");
  Check(lua.script("return bg_view.refs.BgBtn:is_inert()").get<bool>(),
        "Child button ref:is_inert() returns true when parent container is inert");
  lua.script("bg_view.refs.BgContainer:set_inert(false)");

  lua.script("bg_view:set_inert(true)");
  Check(lua.script("return bg_view:is_inert()").get<bool>(), "bg_view:is_inert() returns true");
  Check(!lua.script("return bg_view.refs.BgBtn:is_disabled()").get<bool>(),
        "ref:is_disabled() remains false when view is inert");
  Check(!registry.GetComponent<UIButtonComponent>(bgBtnEnt).isActive, "Inert button has isActive == false");
  Check(!registry.GetComponent<UIFocusComponent>(bgBtnEnt).isFocused, "set_inert(true) clears focus on subtree");

  // Verify ResolveVisualState does not apply :disabled visuals when inert (unless explicitly disabled)
  UIStyleStateComponent st{};
  st.disabled.SetBg(octarine::Color{16, 16, 16, 255});
  registry.AddComponent(bgBtnEnt, st);
  const auto resolvedInertColors =
      octarine::ui::ResolveVisualState(&registry, bgBtnEnt, octarine::Color{32, 48, 64, 255},
                                       octarine::Color{0, 0, 0, 255}, octarine::Color{255, 255, 255, 255});
  CheckEq(resolvedInertColors.bg.r, static_cast<uint8_t>(32),
          "Inert non-disabled button preserves base bg color instead of :disabled color");

  // Pressing Escape fires ONLY modal_view's button (1 click sound, 0 bg_clicks, 1 modal_clicks)
  audioListener.clips.clear();
  eventBus->EmitEvent<KeyInputEvent>(SDLK_ESCAPE, static_cast<SDL_Keymod>(SDL_KMOD_NONE), true);
  CheckEq(lua.get<int>("bg_clicks"), 0, "Inert background button ignores Escape key shortcut");
  CheckEq(lua.get<int>("modal_clicks"), 1, "Active modal button receives Escape key shortcut");
  CheckEq(audioListener.clips.size(), static_cast<size_t>(1), "Only active modal button emits click sound on Escape");

  // Tab focus cycling & explicit navUp/navDown skip inert bgBtnEnt and keep focus on modalBtnEnt
  registry.GetComponent<UIFocusComponent>(modalBtnEnt).navUp = bgBtnEnt;
  btnSys.CycleFocusTab(false);
  CheckEq(btnSys.GetFocusedEntity().id, modalBtnEnt.id, "CycleFocusTab skips inert view entities");
  btnSys.NavigateDirection({0.0f, -1.0f});
  CheckEq(btnSys.GetFocusedEntity().id, modalBtnEnt.id, "NavigateDirection skips inert explicit navUp target");

  // Calling view:refresh() while inert preserves inert state, and set_inert(false) restores it
  lua.script("bg_view:refresh()");
  Check(!registry.GetComponent<UIButtonComponent>(bgBtnEnt).isActive,
        "bg_view:refresh() preserves inert state on buttons");
  lua.script("modal_view:unmount(); bg_view:set_inert(false)");
  Check(registry.GetComponent<UIButtonComponent>(bgBtnEnt).isActive,
        "set_inert(false) restores isActive on non-disabled button");
  eventBus->EmitEvent<KeyInputEvent>(SDLK_ESCAPE, static_cast<SDL_Keymod>(SDL_KMOD_NONE), true);
  CheckEq(lua.get<int>("bg_clicks"), 1, "Restored background button responds to Escape key shortcut");
  lua.script("bg_view:unmount()");
}

void TestCheckedHoverPressPseudoStatesAndControllerParenStrip() {
  std::cout << "[ui] :checked:hover / :checked:press pseudo states + controller method() stripping\n";
  sol::state lua;
  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<RenderQueue>(RenderQueue(64));
  registry.RegisterBulkSystem(UILayoutSystem());

  auto eventBus = std::make_unique<EventBus>();
  auto& btnSys = registry.Set<UIButtonSystem>(UIButtonSystem{});
  btnSys.Init(&registry, eventBus);

  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);

  UIRuntime uiRuntime(&lua, &registry, nullptr);
  sol::table uiTbl = lua.create_table();
  uiRuntime.InstallLuaFunctions(uiTbl);
  lua["ui"] = uiTbl;

  // 1. Parse explicit :checked:hover and :checked:press rules via OssParser
  const OssParseResult ossRes = OssParser::Parse(R"(
    .toggle {
      background-color: #202030;
      border-color: #404050;
    }
    .toggle:hover {
      background-color: #303045;
      border-color: #8080a0;
    }
    .toggle:press {
      background-color: #151520;
    }
    .toggle:focus {
      border-color: #ffd166;
    }
    .toggle:checked {
      background-color: #06d6a0;
    }
    .toggle:checked:hover {
      background-color: #26f6c0;
    }
    .toggle:checked:press {
      background-color: #049670;
    }
  )");
  Check(ossRes.ok, "OssParser parses :checked:hover and :checked:press rules");
  const auto resolvedStyle = ossRes.stylesheet.Resolve("Button", {"toggle"}, "", {});
  Check(resolvedStyle.HasPseudoStates(), "OssResolvedStyle detects checkedHover/checkedPress pseudo states");
  const UIStyleStateComponent explicitComp = resolvedStyle.BuildStyleStateComponent();
  Check(explicitComp.checkedHover.HasBg() && explicitComp.checkedHover.bgColor.r == 0x26,
        ":checked:hover patch parsed with background #26f6c0");
  Check(explicitComp.checkedPress.HasBg() && explicitComp.checkedPress.bgColor.g == 0x96,
        ":checked:press patch parsed with background #049670");

  // 2. Verify ResolveVisualState with explicit :checked:hover / :checked:press and focus preservation
  UIButtonComponent btn;
  UIFocusComponent foc;
  foc.isChecked = true;
  foc.isFocused = true;
  btn.isHovered = true;
  const Entity explicitEnt = registry.CreateEntityWithBundle(btn, foc, explicitComp);
  const auto explicitHoverColors = octarine::ui::ResolveVisualState(&registry, explicitEnt, {0x20, 0x20, 0x30, 255},
                                                                    {0x40, 0x40, 0x50, 255}, {255, 255, 255, 255});
  CheckEq(explicitHoverColors.bg.r, static_cast<uint8_t>(0x26),
          "Explicit :checked:hover background overrides :checked background");
  CheckEq(explicitHoverColors.border.r, static_cast<uint8_t>(0xff),
          "Checked + focused element preserves :focus border color");

  // 3. Verify fallback luminance delta (+24 on hover, -24 on press) when no explicit :checked:hover/:checked:press
  UIStyleStateComponent fallbackComp{};
  fallbackComp.checked.SetBg({100, 120, 140, 255});
  fallbackComp.hover.SetBg({50, 50, 50, 255});
  fallbackComp.hover.SetBorder({200, 210, 220, 255});
  fallbackComp.press.SetBg({20, 20, 20, 255});
  const Entity fallbackEnt = registry.CreateEntityWithBundle(btn, foc, fallbackComp);
  const auto synthHover =
      octarine::ui::ResolveVisualState(&registry, fallbackEnt, {10, 10, 10, 255}, {0, 0, 0, 255}, {255, 255, 255, 255});
  CheckEq(synthHover.bg.r, static_cast<uint8_t>(124),
          "Fallback :checked + hover brightens checked bg R by +24 instead of using unchecked :hover bg");
  CheckEq(synthHover.border.r, static_cast<uint8_t>(200),
          "Fallback :checked + hover still applies border from :hover patch");

  registry.GetComponent<UIButtonComponent>(fallbackEnt).isHovered = false;
  registry.GetComponent<UIButtonComponent>(fallbackEnt).isPressed = true;
  const auto synthPress =
      octarine::ui::ResolveVisualState(&registry, fallbackEnt, {10, 10, 10, 255}, {0, 0, 0, 255}, {255, 255, 255, 255});
  CheckEq(synthPress.bg.r, static_cast<uint8_t>(76), "Fallback :checked + press darkens checked bg R by -24");

  // 4. Verify InvokeController strips trailing "()" on on-click="on_action()"
  lua.script(R"lua(
    paren_calls = 0
    local ctrl = {
      on_action = function(self) paren_calls = paren_calls + 1 end
    }
    paren_view = ui.mount([[
      <OXML>
        <Canvas width="400px" height="300px">
          <Button ref="ActBtn" width="100px" height="40px" text="Go" key="escape" on-click="on_action()" />
        </Canvas>
      </OXML>
    ]], { controller = ctrl })
  )lua");
  registry.Update(0.016f);
  eventBus->EmitEvent<KeyInputEvent>(SDLK_ESCAPE, static_cast<SDL_Keymod>(SDL_KMOD_NONE), true);
  CheckEq(lua.get<int>("paren_calls"), 1, "on-click=\"on_action()\" strips parens and invokes controller.on_action");
  lua.script("paren_view:unmount()");
}

void TestGamepadAndFocusNavigationFixes() {
  std::cout << "[gamepad-focus] Spacebar non-trigger, Enter/South on bound focus, slider step, repeater focus\n";

  sol::state lua;
  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<RenderQueue>(RenderQueue(64));
  auto& inputSys = registry.Set<InputSystem>(InputSystem());
  auto eventBus = std::make_unique<EventBus>();
  inputSys.SubscribeToEvents(eventBus, &registry);
  auto& btnSys = registry.Set<UIButtonSystem>(UIButtonSystem());
  btnSys.Init(&registry, eventBus);
  registry.RegisterBulkSystem(UILayoutSystem());
  registry.RegisterBulkSystem(RenderUIPrimitiveSystem());

  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::table, sol::lib::string);
  UIRuntime uiRuntime(&lua, &registry, nullptr);
  sol::table uiTbl = lua.create_table();
  uiRuntime.InstallLuaFunctions(uiTbl);
  lua["ui"] = uiTbl;
  LuaSystemBinding<InputSystem>::bind(lua, inputSys);

  lua.script(R"lua(
    clicks_a = 0
    clicks_b = 0
    slider_val = 0.5
    state = ui.observable({ items = { { id = "one" }, { id = "two" }, { id = "three" } } })
    local ctrl = {
      on_a = function(self) clicks_a = clicks_a + 1 end,
      on_b = function(self) clicks_b = clicks_b + 1 end,
      on_slider = function(self, v) slider_val = v end,
      on_item = function(self, item) end,
    }
    gp_view = ui.mount([[
      <OXML>
        <Canvas width="800px" height="600px">
          <Column gap="8px" padding="10px">
            <Button ref="BtnA" width="120px" height="40px" text="A" key="return" on-click="on_a" />
            <Button ref="BtnB" width="120px" height="40px" text="B" key="escape" controller-button="west" on-click="on_b" />
            <Slider ref="VolSlider" width="200px" height="20px" min="0" max="1" step="0.1" value="0.5" on-change="on_slider" />
            <Column ref="CardCol" width="120px" height="40px" focusable="false" on-click="on_a" />
            <Row ref="List" gap="6px">
              <Button each="item in items" width="80px" height="30px" text="{item.id}" on-click="on_item" />
            </Row>
          </Column>
        </Canvas>
      </OXML>
    ]], { context = state, controller = ctrl })
  )lua");

  registry.Update(0.016f);

  const Entity cardCol = lua["gp_view"]["refs"]["CardCol"]["entity"].get<Entity>();
  Check(
      registry.HasComponent<UIFocusComponent>(cardCol) && !registry.GetComponent<UIFocusComponent>(cardCol).isFocusable,
      "<Column focusable='false' on-click='...'> honors focusable=false");

  const Entity btnA = lua["gp_view"]["refs"]["BtnA"]["entity"].get<Entity>();
  const Entity btnB = lua["gp_view"]["refs"]["BtnB"]["entity"].get<Entity>();
  const Entity slider = lua["gp_view"]["refs"]["VolSlider"]["entity"].get<Entity>();
  CheckEq(registry.GetComponent<UIButtonComponent>(btnB).controllerButton, std::string("west"),
          "OXML controller-button attribute populates UIButtonComponent.controllerButton");

  // Focusing BtnA and pressing Space must NOT trigger BtnA
  btnSys.SetFocus(btnA);
  eventBus->EmitEvent<KeyInputEvent>(SDLK_SPACE, static_cast<SDL_Keymod>(SDL_KMOD_NONE), true);
  CheckEq(lua.get<int>("clicks_a"), 0, "Spacebar does NOT trigger focused button via focus navigation");

  // Focusing BtnB (which has key="escape") and pressing Enter or Gamepad South triggers BtnB, not BtnA!
  btnSys.SetFocus(btnB);
  eventBus->EmitEvent<KeyInputEvent>(SDLK_RETURN, static_cast<SDL_Keymod>(SDL_KMOD_NONE), true);
  CheckEq(lua.get<int>("clicks_b"), 1, "Enter triggers focused BtnB even when BtnB has key='escape'");
  CheckEq(lua.get<int>("clicks_a"), 0, "Enter does NOT fall through to BtnA when BtnB is focused");

  eventBus->EmitEvent<GamepadButtonEvent>(0, SDL_GAMEPAD_BUTTON_SOUTH, "south", true);
  CheckEq(lua.get<int>("clicks_b"), 2, "Gamepad South triggers focused BtnB");

  // Focusing slider and pressing Right/Left steps value
  btnSys.SetFocus(slider);
  eventBus->EmitEvent<KeyInputEvent>(SDLK_RIGHT, static_cast<SDL_Keymod>(SDL_KMOD_NONE), true);
  Check(std::abs(lua.get<float>("slider_val") - 0.6f) < 0.01f, "Right arrow steps focused Slider up by step");
  eventBus->EmitEvent<GamepadButtonEvent>(0, SDL_GAMEPAD_BUTTON_DPAD_LEFT, "dpad_left", true);
  Check(std::abs(lua.get<float>("slider_val") - 0.5f) < 0.01f, "D-Pad Left steps focused Slider down by step");

  // Repeater focus preservation across rebuild
  const Entity listEnt = lua["gp_view"]["refs"]["List"]["entity"].get<Entity>();
  const auto beforeChildren = registry.GetChildren(listEnt);
  CheckEq(beforeChildren.size(), static_cast<size_t>(3), "Repeater spawned 3 buttons");
  if (beforeChildren.size() >= 3) {
    btnSys.SetFocus(beforeChildren[1]);
    Check(registry.GetComponent<UIFocusComponent>(beforeChildren[1]).isFocused, "Repeater item #2 focused");

    lua.script("state.items = { { id = 'alpha' }, { id = 'beta' }, { id = 'gamma' } }");
    registry.Update(0.016f);
    const auto afterChildren = registry.GetChildren(listEnt);
    CheckEq(afterChildren.size(), static_cast<size_t>(3), "Repeater respawned 3 buttons on refresh");
    if (afterChildren.size() >= 3) {
      Check(registry.GetComponent<UIFocusComponent>(afterChildren[1]).isFocused,
            "Repeater rebuild preserves focus on item index #2");
    }
  }

  // view:focus_first() focuses BtnA
  btnSys.SetFocus(Entity(static_cast<EcsId>(-1)));
  lua.script("gp_view:focus_first()");
  Check(registry.GetComponent<UIFocusComponent>(btnA).isFocused, "view:focus_first() focuses first focusable child");

  lua.script("gp_view:unmount()");
}

void TestOxmlGamepadOnFocusBorderWidthAndHotplug() {
  std::cout << "[gamepad-focus-v2] gamepad attr, on-focus, :focus border-width, hotplug & South focus, inert scroll\n";

  sol::state lua;
  Registry registry;
  GameConfig cfg{};
  cfg.windowWidth = 800;
  cfg.windowHeight = 600;
  registry.Set<GameConfig>(cfg);
  ViewportInfo vp{};
  vp.isFocused = true;
  vp.isHovered = true;
  vp.width = 800.0f;
  vp.height = 600.0f;
  registry.Set<ViewportInfo>(vp);
  registry.Set<RenderQueue>(RenderQueue(128));
  auto& inputSys = registry.Set<InputSystem>(InputSystem());
  auto eventBus = std::make_unique<EventBus>();
  inputSys.SubscribeToEvents(eventBus, &registry);
  auto& btnSys = registry.Set<UIButtonSystem>(UIButtonSystem());
  btnSys.Init(&registry, eventBus);
  registry.RegisterBulkSystem(UILayoutSystem());
  registry.RegisterBulkSystem(RenderUIPrimitiveSystem());

  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::table, sol::lib::string);
  UIRuntime uiRuntime(&lua, &registry, nullptr);
  sol::table uiTbl = lua.create_table();
  uiRuntime.InstallLuaFunctions(uiTbl);
  lua["ui"] = uiTbl;
  LuaSystemBinding<InputSystem>::bind(lua, inputSys);

  lua.script(R"lua(
    focus_log = {}
    click_focus_before = ""
    west_clicks = 0
    tile_vm = ui.observable({
      tiles = { { id = "alpha" }, { id = "beta" } },
      focused_id = "",
    })
    local ctrl = {
      on_tile_focus = function(self, item)
        table.insert(focus_log, item.id)
        tile_vm.focused_id = item.id
      end,
      on_tile_click = function(self, item)
        click_focus_before = tile_vm.focused_id
      end,
      on_west = function(self) west_clicks = west_clicks + 1 end,
    }
    v2_view = ui.mount([[
      <OXML>
        <Canvas width="800px" height="600px">
          <Column gap="8px" padding="10px">
            <Button ref="ThickBtn" class="thick-focus" width="120px" height="40px"
                    text="Thick" gamepad="west" on-click="on_west" />
            <Button ref="AutoBtn" class="auto-focus" width="120px" height="40px" text="Auto" />
            <Row ref="TileRow" gap="6px">
              <Button each="item in tiles" width="80px" height="30px" text="{item.id}"
                      on-focus="on_tile_focus" on-click="on_tile_click" />
            </Row>
            <ScrollView ref="ActiveScroll" width="200px" height="80px">
              <Column width="200px" height="300px">
                <Button ref="InScrollBtn" width="180px" height="40px" text="Inside" />
              </Column>
            </ScrollView>
          </Column>
        </Canvas>
      </OXML>
    ]], {
      context = tile_vm,
      controller = ctrl,
      styles = {
        [[
          .thick-focus { border-color: #404040; border-width: 1px; }
          .thick-focus:focus { border-color: #FFD166; border-width: 4px; }
          .auto-focus { border-color: #404040; border-width: 1px; }
          .auto-focus:focus { border-color: #50E3C2; }
        ]]
      }
    })

    inert_bg = ui.mount([[
      <OXML>
        <Canvas width="800px" height="600px">
          <ScrollView ref="InertScroll" width="200px" height="80px">
            <Column width="200px" height="300px" />
          </ScrollView>
        </Canvas>
      </OXML>
    ]])
    inert_bg:set_inert(true)
  )lua");

  registry.Update(0.016f);

  const Entity thickBtn = lua["v2_view"]["refs"]["ThickBtn"]["entity"].get<Entity>();
  const Entity autoBtn = lua["v2_view"]["refs"]["AutoBtn"]["entity"].get<Entity>();
  const Entity activeScroll = lua["v2_view"]["refs"]["ActiveScroll"]["entity"].get<Entity>();
  const Entity inertScroll = lua["inert_bg"]["refs"]["InertScroll"]["entity"].get<Entity>();
  const Entity inScrollBtn = lua["v2_view"]["refs"]["InScrollBtn"]["entity"].get<Entity>();
  CheckEq(registry.GetComponent<UIButtonComponent>(thickBtn).controllerButton, std::string("west"),
          "OXML gamepad='west' populates controllerButton");

  // Unbound South press when nothing is focused focuses first focusable button (ThickBtn)
  eventBus->EmitEvent<GamepadButtonEvent>(0, SDL_GAMEPAD_BUTTON_SOUTH, "south", true);
  Check(registry.GetComponent<UIFocusComponent>(thickBtn).isFocused,
        "Pressing South when unfocused focuses first focusable button");
  CheckEq(lua.get<int>("west_clicks"), 0, "Initial South focus recovery does not immediately activate button");

  // Hotplug auto-focus when nothing is focused
  btnSys.SetFocus(Entity(static_cast<EcsId>(-1)));
  btnSys.OnGamepadConnected();
  Check(registry.GetComponent<UIFocusComponent>(thickBtn).isFocused,
        "OnGamepadConnected auto-focuses first focusable button when unfocused");

  // Gamepad shortcut using canonical 'west' matches gamepad="west"
  eventBus->EmitEvent<GamepadButtonEvent>(0, SDL_GAMEPAD_BUTTON_WEST, "west", true);
  CheckEq(lua.get<int>("west_clicks"), 1, "gamepad='west' triggers on canonical GamepadButtonEvent");

  // Verify :focus border-width explicit (4px) vs fallback (2px)
  const auto& thickStyle = registry.GetComponent<UIStyleStateComponent>(thickBtn);
  Check(thickStyle.focus.HasBorderWidth() && thickStyle.focus.borderWidth == 4,
        ":focus border-width: 4px parsed into UIStylePatch");
  const auto thickResolved =
      octarine::ui::ResolveVisualState(&registry, thickBtn, {0, 0, 0, 255}, {0, 0, 0, 255}, {255, 255, 255, 255});
  CheckEq(thickResolved.borderWidth, 4.0f, "Resolved borderWidth honors explicit :focus border-width");

  btnSys.SetFocus(autoBtn);
  const auto& autoStyle = registry.GetComponent<UIStyleStateComponent>(autoBtn);
  Check(!autoStyle.focus.HasBorderWidth() && autoStyle.focus.HasBorder(),
        ":focus without border-width keeps HasBorderWidth() == false");

  // Navigate to repeater tiles via focus: on-focus passes repeater item (which mutates observable & rebuilds repeater)
  const Entity tileRow = lua["v2_view"]["refs"]["TileRow"]["entity"].get<Entity>();
  const auto tilesBefore = registry.GetChildren(tileRow);
  CheckEq(tilesBefore.size(), static_cast<size_t>(2), "TileRow spawned 2 tile buttons");
  btnSys.SetFocus(tilesBefore[0]);
  CheckEq(lua["focus_log"][1].get<std::string>(), std::string("alpha"),
          "Keyboard/gamepad focus fires on-focus with repeater item");

  // Repeater rebuilt on observable mutation; re-fetch live children and verify focus preserved without loop
  registry.Update(0.016f);
  const auto tiles = registry.GetChildren(tileRow);
  CheckEq(tiles.size(), static_cast<size_t>(2), "TileRow preserves 2 live children after on-focus refresh");
  Check(registry.GetComponent<UIFocusComponent>(tiles[0]).isFocused,
        "Repeater rebuild preserves focus on tiles[0] after on-focus refresh");

  // Mouse click on unfocused tiles[1] does NOT fire on-focus before on-click (click_focus_before stays 'alpha')
  const auto& t2Rect = registry.GetComponent<UIRectComponent>(tiles[1]);
  SDL_MouseButtonEvent mdown{};
  mdown.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
  mdown.button = SDL_BUTTON_LEFT;
  mdown.x = t2Rect.Center().x;
  mdown.y = t2Rect.Center().y;
  eventBus->EmitEvent<MouseInputEvent>(mdown);
  CheckEq(lua.get<std::string>("click_focus_before"), std::string("alpha"),
          "Mouse press suppresses on-focus before on-click so locked tile inspects instead of double-activating");

  // Repeater rebuild restores focus WITHOUT re-invoking on-focus loop
  const size_t focusCountBefore = lua.get<sol::table>("focus_log").size();
  lua.script("tile_vm.tiles = { { id = 'alpha' }, { id = 'beta' } }");
  registry.Update(0.016f);
  CheckEq(lua.get<sol::table>("focus_log").size(), focusCountBefore,
          "Repeater rebuild preserves focus without re-triggering on-focus");

  // Right-stick scroll prefers focused ancestor ScrollView and ignores inert background ScrollView
  btnSys.SetFocus(inScrollBtn);
  inputSys.SetGamepadAxis(SDL_GAMEPAD_AXIS_RIGHTY, 1.0f);
  btnSys.TickAnalogNavigation(0.5f);
  Check(registry.GetComponent<UIScrollComponent>(activeScroll).scrollY > 0.0f,
        "Right-stick scrolls ancestor ScrollView of focused widget");
  CheckEq(registry.GetComponent<UIScrollComponent>(inertScroll).scrollY, 0.0f,
          "Inert background ScrollView is NOT scrolled by right-stick");

  lua.script("v2_view:unmount(); inert_bg:unmount()");
  registry.ValidateInvariants();
}

class TestUiBindingContext final : public LuaBindingContext {
 public:
  explicit TestUiBindingContext(Registry* reg) : registry_(reg) {}
  [[nodiscard]] Registry* GetRegistry() const override { return registry_; }
  [[nodiscard]] SDL_Renderer* GetRenderer() const override { return nullptr; }
  [[nodiscard]] EngineContext& GetContext() override { return ctx_; }
  void LoadScene(const std::string& /*scenePath*/) override {}
  void ReloadScene() override {}
  void StopScene() override {}
  void TrackSceneAssets(const std::vector<std::string>& /*assetIds*/) override {}
  [[nodiscard]] bool IsBakeMode() const override { return false; }
  void RecordBakeValidationFailures(int /*failures*/) override {}
  [[nodiscard]] std::string GetProjectPath() const override { return {}; }
  std::string GetSaveDataPath() override { return {}; }
  void RequestQuit() override {}

 private:
  Registry* registry_ = nullptr;
  EngineContext ctx_{};
};

void TestLuaFocusApiAnalogSliderAndScrollFallback() {
  // 1. ui.focus / ui.focused fallback path (no UIButtonSystem registered in Registry)
  {
    sol::state lua;
    Registry fallbackReg;
    TestUiBindingContext bindCtx(&fallbackReg);
    lua.open_libraries(sol::lib::base);
    LuaModuleBinding<UIModule>::install(lua, bindCtx);
    const auto res = lua.safe_script(R"(
      assert(ui.get_focused() == nil, "ui.get_focused() returns nil when nothing is focused")
      ui.focus(nil)
    )");
    Check(res.valid(), "ui.get_focused() and ui.focus(nil) work without UIButtonSystem");

    const Entity e1 = fallbackReg.CreateEntity();
    fallbackReg.AddComponent(e1, UIRectComponent{});
    UIFocusComponent f1;
    f1.isFocusable = true;
    fallbackReg.AddComponent(e1, f1);
    lua["e1"] = e1;
    const auto res2 = lua.safe_script(R"(
      ui.focus(e1)
      assert(ui.get_focused() == e1, "ui.get_focused() returns focused entity via fallback")
      ui.focus(nil)
      assert(ui.get_focused() == nil, "ui.focus(nil) clears focus via fallback")
    )");
    Check(res2.valid(), "ui.focus(entity) and ui.focus(nil) fallback work");

    // Exercise UIStyleStateComponentLuaBinding border_width parsing
    const sol::object styleTbl = lua.safe_script("return { focus = { border_width = 3 } }").get<sol::object>();
    const auto parsedStyle = LuaBinding<UIStyleStateComponent>::fromLua(styleTbl);
    Check(parsedStyle.focus.HasBorderWidth() && parsedStyle.focus.borderWidth == 3,
          "LuaBinding<UIStyleStateComponent>::fromLua parses border_width");
  }

  // 2. ui.focus / ui.focused with UIButtonSystem + analog left-stick slider + right-stick scroll fallback
  auto eventBus = std::make_unique<EventBus>();
  sol::state lua;
  Registry registry;
  GameConfig cfg;
  cfg.windowWidth = 800;
  cfg.windowHeight = 600;
  registry.Set<GameConfig>(cfg);
  registry.Set<ViewportInfo>(ViewportInfo{.x = 0.0f, .y = 0.0f, .width = 800.0f, .height = 600.0f, .isFocused = true});
  auto& inputSys = registry.Set<InputSystem>(InputSystem{});
  inputSys.SubscribeToEvents(eventBus, &registry);
  auto& btnSys = registry.Set<UIButtonSystem>(UIButtonSystem{});
  btnSys.Init(&registry, eventBus);
  registry.RegisterBulkSystem(UILayoutSystem());

  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::table, sol::lib::string);
  TestUiBindingContext bindCtx(&registry);
  LuaModuleBinding<UIModule>::install(lua, bindCtx);
  LuaSystemBinding<InputSystem>::bind(lua, inputSys);

  lua.script(R"(
    vm = ui.observable({ vol = 50 })
    view = ui.mount([[
      <OXML>
        <Canvas width="800px" height="600px">
          <Column width="400px" height="500px" gap="12">
            <Slider ref="VolSlider" min="0" max="100" step="10" bind-value="vol" width="200px" height="24px" />
            <Button ref="DoneBtn" text="Done" width="120px" height="36px" />
            <ScrollView ref="FallbackScroll" width="200px" height="100px" scroll="vertical">
              <Column width="200px" height="300px">
                <Label text="Row 1" height="40px" />
              </Column>
            </ScrollView>
          </Column>
        </Canvas>
      </OXML>
    ]], { context = vm })
  )");

  registry.Update(0.016f);

  const Entity sliderEnt = lua["view"]["refs"]["VolSlider"]["entity"].get<Entity>();
  const Entity doneBtn = lua["view"]["refs"]["DoneBtn"]["entity"].get<Entity>();
  const Entity fallbackScroll = lua["view"]["refs"]["FallbackScroll"]["entity"].get<Entity>();
  lua["slider_ent"] = sliderEnt;

  const auto focusRes = lua.safe_script(R"(
    assert(ui.get_focused() == nil)
    ui.focus(slider_ent)
    assert(ui.get_focused() == slider_ent, "ui.get_focused() returns slider via UIButtonSystem")
  )");
  Check(focusRes.valid(), "ui.focus / ui.get_focused work with UIButtonSystem");

  // Analog left-stick right adjusts focused slider + repeats when held
  inputSys.SetGamepadAxis(SDL_GAMEPAD_AXIS_LEFTX, 1.0f);
  btnSys.TickAnalogNavigation(0.10f);  // initial step: 50 -> 60
  btnSys.TickAnalogNavigation(0.35f);  // repeat step: 60 -> 70
  CheckEq(lua["vm"]["vol"].get<int>(), 70, "Left-stick X adjusts focused slider with initial + repeat step");

  // Left-stick down navigates focus away from slider to DoneBtn
  inputSys.SetGamepadAxis(SDL_GAMEPAD_AXIS_LEFTX, 0.0f);
  inputSys.SetGamepadAxis(SDL_GAMEPAD_AXIS_LEFTY, 1.0f);
  btnSys.TickAnalogNavigation(0.05f);
  Check(registry.GetComponent<UIFocusComponent>(doneBtn).isFocused,
        "Left-stick Y navigates focus from slider to DoneBtn");

  // Clear focus and verify right-stick scroll falls back to top interactive ScrollView
  lua.script("ui.focus(nil)");
  Check(!registry.GetComponent<UIFocusComponent>(doneBtn).isFocused, "ui.focus(nil) clears UIButtonSystem focus");
  inputSys.SetGamepadAxis(SDL_GAMEPAD_AXIS_LEFTY, 0.0f);
  inputSys.SetGamepadAxis(SDL_GAMEPAD_AXIS_RIGHTY, 1.0f);
  btnSys.TickAnalogNavigation(0.5f);
  Check(registry.GetComponent<UIScrollComponent>(fallbackScroll).scrollY > 0.0f,
        "Right-stick scrolls top interactive ScrollView when nothing is focused");

  lua.script("view:unmount()");
  registry.ValidateInvariants();
}

constexpr unsigned char kMinimalTestTtf[] = {
    0x00, 0x01, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x80, 0x00, 0x03, 0x00, 0x20, 0x4F, 0x53, 0x2F, 0x32, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xAC, 0x00, 0x00, 0x00, 0x56, 0x63, 0x6D, 0x61, 0x70, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x04, 0x00, 0x00, 0x00, 0x2C, 0x67, 0x6C, 0x79, 0x66, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x30, 0x00,
    0x00, 0x00, 0x22, 0x68, 0x65, 0x61, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x54, 0x00, 0x00, 0x00, 0x36,
    0x68, 0x68, 0x65, 0x61, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x8C, 0x00, 0x00, 0x00, 0x24, 0x68, 0x6D, 0x74,
    0x78, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0xB0, 0x00, 0x00, 0x00, 0x06, 0x6C, 0x6F, 0x63, 0x61, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x01, 0xB8, 0x00, 0x00, 0x00, 0x06, 0x6D, 0x61, 0x78, 0x70, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x01, 0xC0, 0x00, 0x00, 0x00, 0x20, 0x6E, 0x61, 0x6D, 0x65, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0xE0,
    0x00, 0x00, 0x00, 0x06, 0x70, 0x6F, 0x73, 0x74, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0xE8, 0x00, 0x00, 0x00,
    0x20, 0x00, 0x01, 0x02, 0x58, 0x01, 0x90, 0x00, 0x05, 0x00, 0x00, 0x01, 0xF4, 0x01, 0xF4, 0x00, 0x00, 0x00, 0x64,
    0x01, 0xF4, 0x01, 0xF4, 0x00, 0x00, 0x01, 0x2C, 0x00, 0x32, 0x00, 0xFA, 0x00, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x54, 0x45, 0x53, 0x54, 0x00, 0x40, 0x00, 0x20, 0x00, 0x7E, 0x03, 0x20, 0xFF, 0x38, 0x00, 0x00, 0x03,
    0x20, 0x00, 0xC8, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x03,
    0x00, 0x01, 0x00, 0x00, 0x00, 0x0C, 0x00, 0x04, 0x00, 0x20, 0x00, 0x00, 0x00, 0x04, 0x00, 0x04, 0x00, 0x01, 0x00,
    0x00, 0x00, 0x7E, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x20, 0xFF, 0xFF, 0xFF, 0xE1, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x01, 0x00, 0x32, 0x00, 0x00, 0x02, 0x26, 0x02, 0xBC, 0x00, 0x03, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x00,
    0x32, 0x01, 0xF4, 0x00, 0x00, 0xFE, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x02, 0xBC, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x5F, 0x0F, 0x3C, 0xF5, 0x00, 0x0B, 0x03, 0xE8, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x32, 0x00, 0x00,
    0x02, 0x26, 0x02, 0xBC, 0x00, 0x00, 0x00, 0x08, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00,
    0x00, 0x03, 0x20, 0xFF, 0x38, 0x00, 0x00, 0x02, 0x58, 0x00, 0x32, 0x00, 0x00, 0x02, 0x26, 0x00, 0x01, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x58, 0x00, 0x32, 0x00,
    0x32, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x11, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x04,
    0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xFF, 0xCE, 0x00, 0x32, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

void TestPixelSnappingNineSliceClampAndSharpText() {
  std::cout << "[pixel-sharp] Pixel-snapped UI layout, 9-slice clamping, and nearest integer-scale text\n";

  // 1. UILayoutSystem snaps odd-height flex centering and shared flex-row boundaries to integers
  {
    Registry registry;
    registry.Set<GameConfig>(GameConfig{});
    registry.Set<RenderQueue>(RenderQueue(64));
    registry.RegisterBulkSystem(UILayoutSystem());

    const Entity canvas = registry.CreateEntityWithBundle(UICanvasComponent(true, 1512.0f, 945.0f, 1));
    UIFlexComponent canvasFlex(FlexDirection::Row, 0.0f, 0.0f, FlexAlign::Center, FlexAlign::Center);
    registry.AddComponent(canvas, canvasFlex);

    UILayoutBoxComponent modalBox;
    modalBox.SetWidthPx(400.0f);
    modalBox.SetHeightPx(600.0f);
    const Entity modal = registry.CreateEntityWithBundle(modalBox, SquarePrimitiveComponent{});
    registry.SetParent(modal, canvas);

    registry.Update(0.016f);
    const auto& modalRect = registry.GetComponent<UIRectComponent>(modal);
    CheckEq(modalRect.top, 173.0f, "Odd canvas height 945 centers 600px child on integer top=173");
    CheckEq(modalRect.bottom, 773.0f, "Odd canvas height 945 centers 600px child on integer bottom=773");
    CheckEq(modalRect.Height(), 600.0f, "Snapped centered child preserves exact 600px height");

    const Entity rowCanvas = registry.CreateEntityWithBundle(UICanvasComponent(true, 100.0f, 40.0f, 2));
    registry.AddComponent(rowCanvas,
                          UIFlexComponent(FlexDirection::Row, 0.0f, 0.0f, FlexAlign::Start, FlexAlign::Start));
    Entity cols[3];
    for (Entity& col : cols) {
      UILayoutBoxComponent colBox;
      colBox.SetWidthFr(1.0f);
      colBox.SetHeightPx(20.0f);
      col = registry.CreateEntityWithBundle(colBox, SquarePrimitiveComponent{});
      registry.SetParent(col, rowCanvas);
    }

    registry.Update(0.016f);
    const auto& r0 = registry.GetComponent<UIRectComponent>(cols[0]);
    const auto& r1 = registry.GetComponent<UIRectComponent>(cols[1]);
    const auto& r2 = registry.GetComponent<UIRectComponent>(cols[2]);
    CheckEq(r0.left, 0.0f, "3-col flex split starts c0 at 0");
    CheckEq(r0.right, 33.0f, "3-col flex split snaps c0.right to 33");
    CheckEq(r1.left, 33.0f, "c1.left shares snapped edge 33 with c0.right (zero gap/overlap)");
    CheckEq(r1.right, 67.0f, "3-col flex split snaps c1.right to 67");
    CheckEq(r2.left, 67.0f, "c2.left shares snapped edge 67 with c1.right");
    CheckEq(r2.right, 100.0f, "3-col flex split ends c2 at 100");
  }

  // 2. Integer 9-slice clamping on squeezed odd dest dimensions prevents half-texel UV splits
  {
    RenderQueue rq(32);
    const UIRectComponent rect(10.0f, 20.0f, 25.0f, 41.0f, 4);  // 15x21 squeezed bounds
    SpriteComponent sprite("panel_bg", 32, 32, 0);
    const UINineSliceComponent nine(8.0f, 8.0f, 8.0f, 8.0f);
    const SDL_FRect atlasOffset{0.0f, 0.0f, 32.0f, 32.0f};

    RenderUISpriteSystem::EmitNineSlice(rq, rect, sprite, nine, nullptr, atlasOffset);
    bool allCornersInteger = !rq.IsEmpty();
    for (const RenderKey& key : rq) {
      const auto& sp = key.payload.sprite;
      if (std::floor(sp.destW) != sp.destW || std::floor(sp.destH) != sp.destH ||
          std::floor(sp.srcRect.w) != sp.srcRect.w || std::floor(sp.srcRect.h) != sp.srcRect.h ||
          std::floor(sp.srcRect.x) != sp.srcRect.x || std::floor(sp.srcRect.y) != sp.srcRect.y) {
        allCornersInteger = false;
      }
    }
    Check(allCornersInteger, "EmitNineSlice floors clamped slice bounds to integer pixels/texels");
    CheckEq(rq.begin()->payload.sprite.destW, 7.0f, "15px squeezed width floors slice left/right from 7.5 to 7");
    CheckEq(rq.begin()->payload.sprite.srcRect.w, 7.0f, "15px squeezed width floors slice srcW to 7");
  }

  // 3. RenderTextSystem uses integer raster scale + SDL_SCALEMODE_NEAREST when scale mode != Linear
  {
    SDL_Init(0);
    TTF_Init();
    SDL_Surface* surface = SDL_CreateSurface(128, 128, SDL_PIXELFORMAT_RGBA32);
    SDL_Renderer* sdlRenderer = surface != nullptr ? SDL_CreateSoftwareRenderer(surface) : nullptr;
    Check(sdlRenderer != nullptr, "software SDL_Renderer created for RenderTextSystem check");

    if (sdlRenderer != nullptr) {
      Registry registry;
      registry.Set<GameConfig>(GameConfig{});
      registry.Get<GameConfig>().windowWidth = 1280;
      registry.Get<GameConfig>().windowHeight = 720;
      CameraComponent cam;
      cam.viewport = {0.0f, 0.0f, 1280.0f, 720.0f};
      registry.Set<CameraComponent>(cam);
      registry.Set<RenderQueue>(RenderQueue(32));

      auto& am = registry.Set<AssetManager>(AssetManager{});
      am.SetDefaultScaleMode("pixelart");
      am.AddFontFromMemory("test-16", kMinimalTestTtf, sizeof(kMinimalTestTtf), 16.0f);
      Check(am.GetFont("test-16") != nullptr, "synthetic TTF loads via AddFontFromMemory");

      EngineContext ctx;
      ctx.sdlRenderer = sdlRenderer;
      ctx.sceneRenderScale = 2.25f;
      registry.Set<EngineContext>(ctx);

      registry.CreateEntityWithBundle(UIRectComponent{10.0f, 10.0f, 200.0f, 40.0f, 1},
                                      TextLabelComponent{{0.0f, 0.0f}, 1, "AAA", "test-16"});

      TextLabelComponent fixedText{{10.4f, 20.6f}, 1, "BBB", "test-16"};
      fixedText.isFixed = true;
      registry.CreateEntityWithBundle(fixedText);

      registry.RegisterSystem<TextLabelComponent>(RenderTextSystem());
      registry.Update(0.016f);

      const auto& rq = registry.Get<RenderQueue>();
      CheckEq(rq.Size(), static_cast<size_t>(2), "RenderTextSystem emits 2 TextCommands");
      if (rq.Size() == 2) {
        const auto& cmd = rq.begin()->payload.text;
        const auto& fixedCmd = (rq.begin() + 1)->payload.text;
        CheckEq(fixedCmd.destRect.x, 10.0f, "Fixed TextLabelComponent without UIRect snaps x to 10");
        CheckEq(fixedCmd.destRect.y, 21.0f, "Fixed TextLabelComponent without UIRect snaps y to 21");
        SDL_ScaleMode mode = SDL_SCALEMODE_INVALID;
        SDL_GetTextureScaleMode(cmd.texture, &mode);
        Check(mode == SDL_SCALEMODE_NEAREST, "PixelArt/Nearest scale mode uses SDL_SCALEMODE_NEAREST for text");
        float texW = 0.0f;
        float texH = 0.0f;
        SDL_GetTextureSize(cmd.texture, &texW, &texH);
        Check(std::abs(texW - cmd.destRect.w * 2.0f) < 0.05f,
              "Pixel-sharp text quantizes 2.25x sceneRenderScale to 2.0x integer multiple");

        // Switch default scale mode to Linear and verify re-rasterization uses SDL_SCALEMODE_LINEAR + 2.25x
        am.SetDefaultScaleMode("linear");
        registry.Get<RenderQueue>().Clear();
        registry.Update(0.016f);
        const auto& cmdLin = rq.begin()->payload.text;
        SDL_ScaleMode linMode = SDL_SCALEMODE_INVALID;
        SDL_GetTextureScaleMode(cmdLin.texture, &linMode);
        Check(linMode == SDL_SCALEMODE_LINEAR, "Linear scale mode uses SDL_SCALEMODE_LINEAR for text");
        float linTexW = 0.0f;
        SDL_GetTextureSize(cmdLin.texture, &linTexW, nullptr);
        Check(std::abs(linTexW - cmdLin.destRect.w * 2.25f) < 0.05f,
              "Linear text keeps 0.25x fractional raster scale (2.25x)");
      }
    }

    if (sdlRenderer != nullptr) SDL_DestroyRenderer(sdlRenderer);
    if (surface != nullptr) SDL_DestroySurface(surface);
    TTF_Quit();
    SDL_Quit();
  }
}

void TestUiScaleResolution() {
  std::cout << "[ui-scale] ResolveAutoUiScale, ResolveUiScale, clamping, config, and Lua API\n";
  GameConfig cfg;
  Check(!cfg.HasExplicitBaseResolution(), "Default GameConfig has no explicit base resolution");
  CheckEq(octarine::ui::ResolveAutoUiScale(cfg), 1.0f, "ResolveAutoUiScale defaults to 1.0 without config");
  CheckEq(octarine::ui::ResolveUiScale(cfg), 1.0f, "ResolveUiScale defaults to 1.0 without config");

  cfg.SetBaseWidth(640);
  cfg.SetBaseHeight(360);
  cfg.windowWidth = 960;
  cfg.windowHeight = 540;
  Check(cfg.HasExplicitBaseResolution(), "HasExplicitBaseResolution is true after setting base dimensions");
  CheckEq(octarine::ui::ResolveAutoUiScale(cfg), 1.5f, "ResolveAutoUiScale returns 1.5 for 960x540 over 640x360");
  CheckEq(octarine::ui::ResolveUiScale(cfg), 1.5f, "ResolveUiScale returns 1.5 at 1.0 user multiplier");

  cfg.GetEngineOptions().uiScale = 2.0f;
  CheckEq(octarine::ui::ResolveUiScale(cfg), 3.0f, "ResolveUiScale multiplies auto scale by user uiScale");
  cfg.GetEngineOptions().uiScale = 10.0f;
  CheckEq(octarine::ui::ClampUserUiScale(10.0f), 4.0f, "ClampUserUiScale caps upper bound at 4.0");
  CheckEq(octarine::ui::ResolveUiScale(cfg), 4.0f, "ResolveUiScale caps combined scale at 4.0");
  cfg.GetEngineOptions().uiScale = 0.05f;
  CheckEq(octarine::ui::ClampUserUiScale(0.05f), 0.25f, "ClampUserUiScale floors lower bound at 0.25");
  Check(std::abs(octarine::ui::ResolveUiScale(cfg) - 0.375f) < 0.001f, "ResolveUiScale computes 1.5 * 0.25 = 0.375");

  cfg.GetEngineOptions().uiScale = 1.0f;
  cfg.windowWidth = 1280;
  cfg.windowHeight = 900;
  CheckEq(octarine::ui::ResolveAutoUiScale(cfg), 2.0f, "ResolveAutoUiScale picks min axis ratio (2.0 < 2.5)");

  GameConfig loaded;
  Check(loaded.LoadConfig({{"Title", "ScaleTest"},
                           {"StartupScript", "main.lua"},
                           {"BaseResolutionWidth", "640"},
                           {"BaseResolutionHeight", "360"},
                           {"DefaultUIScale", "1.25"}}),
        "LoadConfig parses DefaultUIScale setting");
  Check(std::abs(loaded.GetEngineOptions().uiScale - 1.25f) < 0.001f, "DefaultUIScale stored in EngineOptions");
  loaded.windowWidth = 1280;
  loaded.windowHeight = 720;
  Check(std::abs(octarine::ui::ResolveUiScale(loaded) - 2.5f) < 0.001f,
        "Loaded DefaultUIScale multiplies auto UI scale");

  sol::state lua;
  Registry luaReg;
  auto& luaCfg = luaReg.Set<GameConfig>(GameConfig{});
  luaCfg.SetBaseWidth(640);
  luaCfg.SetBaseHeight(360);
  luaCfg.windowWidth = 960;
  luaCfg.windowHeight = 540;
  TestUiBindingContext bindCtx(&luaReg);
  lua.open_libraries(sol::lib::base, sol::lib::math);
  LuaModuleBinding<UIModule>::install(lua, bindCtx);
  const auto res = lua.safe_script(R"(
    assert(math.abs(ui.get_auto_scale() - 1.5) < 0.001, "ui.get_auto_scale matches 1.5")
    assert(math.abs(ui.get_scale() - 1.5) < 0.001, "ui.get_scale matches 1.5")
    local combined = ui.set_scale(1.25)
    assert(math.abs(combined - 1.875) < 0.001, "ui.set_scale(1.25) returns 1.875")
    assert(math.abs(ui.get_scale() - 1.875) < 0.001, "ui.get_scale reflects updated scale")
    assert(ui.get_scale_mode() == "auto", "ui.get_scale_mode defaults to auto")
    assert(ui.set_scale_mode("integer") == true, "ui.set_scale_mode accepts integer")
    assert(ui.get_scale_mode() == "integer", "ui.get_scale_mode reads integer")
    assert(math.abs(ui.get_auto_scale() - 1.0) < 0.001, "ui.get_auto_scale floors 1.5 -> 1.0 in integer mode")
    assert(ui.set_scale_mode("fractional") == true, "ui.set_scale_mode accepts fractional")
    assert(math.abs(ui.get_auto_scale() - 1.5) < 0.001, "ui.get_auto_scale restores 1.5 in fractional mode")
    assert(ui.set_scale_mode("bogus") == false, "ui.set_scale_mode rejects invalid mode")
    assert(ui.get_scale_mode() == "fractional", "invalid ui.set_scale_mode leaves mode unchanged")
  )");
  Check(res.valid(), "Lua ui.get_scale / ui.get_auto_scale / ui.set_scale / scale_mode work cleanly");
  luaReg.ValidateInvariants();

  sol::state emptyLua;
  Registry emptyReg;
  TestUiBindingContext emptyCtx(&emptyReg);
  emptyLua.open_libraries(sol::lib::base);
  LuaModuleBinding<UIModule>::install(emptyLua, emptyCtx);
  const auto emptyRes = emptyLua.safe_script(R"(
    assert(ui.set_scale_mode("integer") == false, "ui.set_scale_mode returns false without GameConfig")
  )");
  Check(emptyRes.valid(), "Lua ui.set_scale_mode returns false when GameConfig is absent");
  emptyReg.ValidateInvariants();
}

void TestUiScaleModePolicy() {
  std::cout << "[ui-scale] UiScaleMode policy across presentation modes and config parsing\n";
  {
    GameConfig expandCfg;
    expandCfg.SetBaseWidth(1280);
    expandCfg.SetBaseHeight(720);
    expandCfg.GetEngineOptions().presentationMode = PresentationMode::Expand;
    Check(expandCfg.GetEngineOptions().uiScaleMode == UiScaleMode::Auto, "Default uiScaleMode is Auto");

    expandCfg.windowWidth = 1920;
    expandCfg.windowHeight = 1080;
    CheckEq(octarine::ui::ResolveAutoUiScale(expandCfg), 1.0f,
            "Expand + Auto floors 1080p (1.5) to 1.0 for crisp integer HUD");
    expandCfg.GetEngineOptions().uiScale = 1.25f;
    CheckEq(octarine::ui::ResolveUiScale(expandCfg), 1.25f,
            "Expand + Auto still honors manual uiScale multiplier (1.25)");
    expandCfg.GetEngineOptions().uiScale = 1.0f;

    expandCfg.windowWidth = 1512;
    expandCfg.windowHeight = 982;
    CheckEq(octarine::ui::ResolveAutoUiScale(expandCfg), 1.0f,
            "Expand + Auto floors Retina logical 1512x982 (1.181) to 1.0 (2x physical)");

    expandCfg.windowWidth = 2560;
    expandCfg.windowHeight = 1440;
    CheckEq(octarine::ui::ResolveAutoUiScale(expandCfg), 2.0f, "Expand + Auto resolves simulated 2560x1440 to 2.0");

    expandCfg.windowWidth = 800;
    expandCfg.windowHeight = 600;
    Check(std::abs(octarine::ui::ResolveAutoUiScale(expandCfg) - 0.625f) < 0.001f,
          "Expand + Auto preserves smooth downscale < 1.0 (800/1280 = 0.625)");

    expandCfg.windowWidth = 1920;
    expandCfg.windowHeight = 1080;
    expandCfg.GetEngineOptions().uiScaleMode = UiScaleMode::Fractional;
    CheckEq(octarine::ui::ResolveAutoUiScale(expandCfg), 1.5f, "Expand + Fractional preserves 1.5 at 1080p");

    GameConfig letterboxCfg;
    letterboxCfg.SetBaseWidth(640);
    letterboxCfg.SetBaseHeight(360);
    letterboxCfg.windowWidth = 960;
    letterboxCfg.windowHeight = 540;
    letterboxCfg.GetEngineOptions().presentationMode = PresentationMode::Letterbox;
    letterboxCfg.GetEngineOptions().uiScaleMode = UiScaleMode::Integer;
    CheckEq(octarine::ui::ResolveAutoUiScale(letterboxCfg), 1.0f,
            "Letterbox + Integer floors 960x540 over 640x360 to 1.0");

    GameConfig modeCfg;
    Check(modeCfg.LoadConfig({{"Title", "ModeTest"}, {"StartupScript", "main.lua"}, {"DefaultUIScaleMode", "integer"}}),
          "LoadConfig parses DefaultUIScaleMode=integer");
    Check(modeCfg.GetEngineOptions().uiScaleMode == UiScaleMode::Integer,
          "DefaultUIScaleMode=integer stored in EngineOptions");
    Check(modeCfg.LoadConfig({{"Title", "ModeTest"}, {"StartupScript", "main.lua"}, {"UIScaleMode", "fractional"}}),
          "LoadConfig parses UIScaleMode=fractional alias");
    Check(modeCfg.GetEngineOptions().uiScaleMode == UiScaleMode::Fractional,
          "UIScaleMode=fractional alias stored in EngineOptions");
    Check(modeCfg.LoadConfig({{"Title", "ModeTest"}, {"StartupScript", "main.lua"}, {"DefaultUIScaleMode", "invalid"}}),
          "Invalid DefaultUIScaleMode warns cleanly without failing LoadConfig");
    Check(modeCfg.GetEngineOptions().uiScaleMode == UiScaleMode::Fractional,
          "Invalid DefaultUIScaleMode preserves existing uiScaleMode");
  }
}

void TestUiLayoutDynamicScalingAndReversibleResize() {
  std::cout << "[ui-scale] Dynamic layout scaling and clean resize reversibility\n";
  Registry registry;
  auto& cfg = registry.Set<GameConfig>(GameConfig{});
  cfg.SetBaseWidth(640);
  cfg.SetBaseHeight(360);
  cfg.windowWidth = 640;
  cfg.windowHeight = 360;
  registry.Set<RenderQueue>(RenderQueue(64));
  registry.RegisterBulkSystem(UILayoutSystem());

  UIFlexComponent colFlex(FlexDirection::Column, 10.0f, 0.0f, FlexAlign::Start, FlexAlign::Start);
  colFlex.paddingLeft = 12.0f;
  colFlex.paddingTop = 10.0f;
  const Entity fsCanvas = registry.CreateEntityWithBundle(UICanvasComponent(true, 0.0f, 0.0f, 1), colFlex);

  UILayoutBoxComponent b1;
  b1.SetWidthPx(100.0f);
  b1.SetHeightPx(40.0f);
  const Entity c1 = registry.CreateEntityWithBundle(b1, SquarePrimitiveComponent{});
  registry.SetParent(c1, fsCanvas);

  UILayoutBoxComponent b2;
  b2.SetWidthPx(100.0f);
  b2.SetHeightPx(40.0f);
  b2.marginTop = 8.0f;
  const Entity c2 = registry.CreateEntityWithBundle(b2, SquarePrimitiveComponent{});
  registry.SetParent(c2, fsCanvas);

  const Entity expCanvas = registry.CreateEntityWithBundle(UICanvasComponent(true, 200.0f, 100.0f, 2));

  registry.Update(0.016f);
  const auto r1Base = registry.GetComponent<UIRectComponent>(c1);
  const auto r2Base = registry.GetComponent<UIRectComponent>(c2);
  const auto reBase = registry.GetComponent<UIRectComponent>(expCanvas);
  CheckEq(r1Base.left, 12.0f, "1x c1 left is 12");
  CheckEq(r1Base.top, 10.0f, "1x c1 top is 10");
  CheckEq(r1Base.Width(), 100.0f, "1x c1 width is 100");
  CheckEq(r2Base.top, 68.0f, "1x c2 top is 10 + 40 + 10(gap) + 8(margin) = 68");
  CheckEq(reBase.Width(), 200.0f, "1x explicit canvas width is 200");

  cfg.windowWidth = 1280;
  cfg.windowHeight = 720;
  registry.Update(0.016f);
  const auto r1Scaled = registry.GetComponent<UIRectComponent>(c1);
  const auto r2Scaled = registry.GetComponent<UIRectComponent>(c2);
  const auto reScaled = registry.GetComponent<UIRectComponent>(expCanvas);
  CheckEq(r1Scaled.left, 24.0f, "2x c1 left scales to 24");
  CheckEq(r1Scaled.top, 20.0f, "2x c1 top scales to 20");
  CheckEq(r1Scaled.Width(), 200.0f, "2x c1 width scales to 200");
  CheckEq(r1Scaled.Height(), 80.0f, "2x c1 height scales to 80");
  CheckEq(r2Scaled.top, 136.0f, "2x c2 top scales to 136");
  CheckEq(reScaled.Width(), 400.0f, "2x explicit canvas width scales to 400");
  CheckEq(reScaled.Height(), 200.0f, "2x explicit canvas height scales to 200");
  CheckEq(registry.GetComponent<UILayoutBoxComponent>(c1).width, 100.0f, "Authored box width remains unmutated at 100");
  CheckEq(registry.GetComponent<UIFlexComponent>(fsCanvas).gap, 10.0f, "Authored flex gap remains unmutated at 10");

  cfg.windowWidth = 640;
  cfg.windowHeight = 360;
  registry.Update(0.016f);
  const auto r1Reverted = registry.GetComponent<UIRectComponent>(c1);
  const auto r2Reverted = registry.GetComponent<UIRectComponent>(c2);
  const auto reReverted = registry.GetComponent<UIRectComponent>(expCanvas);
  CheckEq(r1Reverted.Width(), 100.0f, "Resize back to 640x360 reverts c1 width to 100");
  CheckEq(r2Reverted.top, 68.0f, "Resize back to 640x360 reverts c2 top to 68");
  CheckEq(reReverted.Width(), 200.0f, "Resize back to 640x360 reverts explicit canvas width to 200");
}

void TestNineSliceUiScaleBorders() {
  std::cout << "[ui-scale] 9-slice border scaling and UI primitive border thickness\n";
  RenderQueue rq(32);
  const UIRectComponent rect(0.0f, 0.0f, 120.0f, 60.0f, 1);
  const SpriteComponent sprite("panel", 48.0f, 48.0f, 0);
  const UINineSliceComponent nine(8.0f, 8.0f, 8.0f, 8.0f);
  const SDL_FRect atlasOffset{0.0f, 0.0f, 48.0f, 48.0f};

  RenderUISpriteSystem::EmitNineSlice(rq, rect, sprite, nine, nullptr, atlasOffset, {255, 255, 255, 255}, 1.5f);
  CheckEq(rq.Size(), static_cast<size_t>(9), "EmitNineSlice at uiScale=1.5 emits 9 SpriteCommands");
  if (!rq.IsEmpty()) {
    const auto& tl = rq.begin()->payload.sprite;
    CheckEq(tl.destW, 12.0f, "9-slice corner destW scales consistently with uiScale (8*1.5=12)");
    CheckEq(tl.destH, 12.0f, "9-slice corner destH scales consistently with uiScale (8*1.5=12)");
    CheckEq(tl.srcRect.w, 8.0f, "9-slice corner srcRect.w stays in unscaled texels (8)");
    CheckEq(tl.srcRect.h, 8.0f, "9-slice corner srcRect.h stays in unscaled texels (8)");
  }

  // Non-squeezed fractional uiScale (e.g., 1.18125f) must not drop source texels from border slices
  {
    RenderQueue rqFrac(16);
    const UIRectComponent barRect(0.0f, 0.0f, 120.0f, 19.0f, 1);
    const SpriteComponent barSprite("bar_track", 64.0f, 16.0f, 0);
    const UINineSliceComponent barNine(8.0f, 4.0f, 8.0f, 4.0f);
    const SDL_FRect barAtlas{0.0f, 0.0f, 64.0f, 16.0f};
    RenderUISpriteSystem::EmitNineSlice(rqFrac, barRect, barSprite, barNine, nullptr, barAtlas, {255, 255, 255, 255},
                                        1.18125f);
    CheckEq(rqFrac.Size(), static_cast<size_t>(9), "EmitNineSlice at uiScale=1.18125 emits 9 SpriteCommands");
    if (rqFrac.Size() == 9) {
      const auto& tl = rqFrac.begin()->payload.sprite;
      CheckEq(tl.destW, 9.0f, "9-slice corner destW rounds 8*1.18125=9.45 -> 9");
      CheckEq(tl.destH, 5.0f, "9-slice corner destH rounds 4*1.18125=4.725 -> 5");
      CheckEq(tl.srcRect.w, 8.0f, "Non-squeezed fractional 9-slice preserves full srcRect.w (8)");
      CheckEq(tl.srcRect.h, 4.0f, "Non-squeezed fractional 9-slice preserves full srcRect.h (4)");
    }
  }

  // Integer 2.0x scale produces exact 2x borders
  {
    RenderQueue rq2x(16);
    RenderUISpriteSystem::EmitNineSlice(rq2x, rect, sprite, nine, nullptr, atlasOffset, {255, 255, 255, 255}, 2.0f);
    if (!rq2x.IsEmpty()) {
      const auto& tl = rq2x.begin()->payload.sprite;
      CheckEq(tl.destW, 16.0f, "9-slice corner destW at 2.0x is 16");
      CheckEq(tl.destH, 16.0f, "9-slice corner destH at 2.0x is 16");
      CheckEq(tl.srcRect.w, 8.0f, "9-slice corner srcRect.w at 2.0x stays 8");
      CheckEq(tl.srcRect.h, 8.0f, "9-slice corner srcRect.h at 2.0x stays 8");
    }
  }

  // Composite XP-bar alignment at uiScale=1.5: 64x16 (slice 8,4,8,4) in dstH=24 matches 18x16 sibling at 27x24
  {
    RenderQueue rqBar(16);
    const UIRectComponent xpRect(0.0f, 0.0f, 96.0f, 24.0f, 1);
    const SpriteComponent xpSprite("xp_track", 64.0f, 16.0f, 0);
    const UINineSliceComponent xpNine(8.0f, 4.0f, 8.0f, 4.0f);
    const SDL_FRect xpAtlas{0.0f, 0.0f, 64.0f, 16.0f};
    RenderUISpriteSystem::EmitNineSlice(rqBar, xpRect, xpSprite, xpNine, nullptr, xpAtlas, {255, 255, 255, 255}, 1.5f);
    if (rqBar.Size() == 9) {
      const auto& top = rqBar.begin()->payload.sprite;
      const auto& mid = (rqBar.begin() + 4)->payload.sprite;
      const auto& bot = (rqBar.begin() + 8)->payload.sprite;
      CheckEq(top.destH, 6.0f, "XP bar top slice scales 4 * 1.5 = 6");
      CheckEq(mid.destH, 12.0f, "XP bar middle slice fills 24 - 6 - 6 = 12");
      CheckEq(bot.destH, 6.0f, "XP bar bottom slice scales 4 * 1.5 = 6");
    }
  }

  // Squeezed 9-slice trims source texels proportionally when destSlice < desiredDest
  {
    RenderQueue rqSqueezed(16);
    const UIRectComponent tightRect(0.0f, 0.0f, 16.0f, 16.0f, 1);
    RenderUISpriteSystem::EmitNineSlice(rqSqueezed, tightRect, sprite, nine, nullptr, atlasOffset, {255, 255, 255, 255},
                                        2.0f);
    CheckEq(rqSqueezed.Size(), static_cast<size_t>(4), "Squeezed 9-slice at 16x16 emits 4 corner SpriteCommands");
    if (rqSqueezed.Size() == 4) {
      const auto& tl = rqSqueezed.begin()->payload.sprite;
      CheckEq(tl.destW, 8.0f, "Squeezed 9-slice corner destW clamps to half width (8)");
      CheckEq(tl.destH, 8.0f, "Squeezed 9-slice corner destH clamps to half height (8)");
      CheckEq(tl.srcRect.w, 4.0f, "Squeezed 9-slice trims srcRect.w proportionally (8 / 2.0 = 4)");
      CheckEq(tl.srcRect.h, 4.0f, "Squeezed 9-slice trims srcRect.h proportionally (8 / 2.0 = 4)");
    }
  }

  CheckEq(octarine::ui::SnapUiThickness(1.0f, 1.5f), 2.0f, "SnapUiThickness rounds 1.0 * 1.5 to 2");
  CheckEq(octarine::ui::SnapUiThickness(0.0f, 2.0f), 0.0f, "SnapUiThickness preserves 0 thickness");

  Registry reg;
  auto& cfg = reg.Set<GameConfig>(GameConfig{});
  cfg.SetBaseWidth(640);
  cfg.SetBaseHeight(360);
  cfg.windowWidth = 1280;
  cfg.windowHeight = 720;
  reg.Set<RenderQueue>(RenderQueue(32));
  SquarePrimitiveComponent sq;
  sq.borderThickness = 2.0f;
  sq.borderColor = {255, 255, 255, 255};
  sq.color = {20, 20, 20, 255};
  reg.CreateEntityWithBundle(UIRectComponent(0.0f, 0.0f, 100.0f, 40.0f, 1), sq);
  reg.RegisterBulkSystem(RenderUIPrimitiveSystem());
  reg.Update(0.016f);

  const auto& prq = reg.Get<RenderQueue>();
  CheckEq(prq.Size(), static_cast<size_t>(5), "SquarePrimitive with border emits fill + 4 edge rects");
  if (prq.Size() == 5) {
    CheckEq((prq.begin() + 1)->payload.square.destRect.h, 4.0f, "UI square border thickness scales 2 -> 4 at 2x");
  }
}

const TextCommand* FindTextCommandInYRange(const RenderQueue& rq, const float minY, const float maxY) {
  for (const RenderKey& key : rq) {
    if (key.payload.text.destRect.y >= minY && key.payload.text.destRect.y <= maxY) {
      return &key.payload.text;
    }
  }
  return nullptr;
}

void TestRenderTextUiScaleNoDoubleWrapAndWorldUnscaled() {
  std::cout << "[ui-scale] UI text scales dynamically without double-wrapping while world text stays unscaled\n";
  SDL_Init(0);
  TTF_Init();
  SDL_Surface* surface = SDL_CreateSurface(128, 128, SDL_PIXELFORMAT_RGBA32);
  SDL_Renderer* sdlRenderer = surface != nullptr ? SDL_CreateSoftwareRenderer(surface) : nullptr;
  Check(sdlRenderer != nullptr, "software SDL_Renderer created for UI scale text check");
  if (sdlRenderer != nullptr) {
    Registry registry;
    auto& cfg = registry.Set<GameConfig>(GameConfig{});
    cfg.SetBaseWidth(640);
    cfg.SetBaseHeight(360);
    cfg.windowWidth = 960;
    cfg.windowHeight = 540;
    CameraComponent cam;
    cam.viewport = {0.0f, 0.0f, 960.0f, 540.0f};
    registry.Set<CameraComponent>(cam);
    registry.Set<RenderQueue>(RenderQueue(32));

    auto& am = registry.Set<AssetManager>(AssetManager{});
    am.SetDefaultScaleMode("pixelart");
    am.AddFontFromMemory("test-16", kMinimalTestTtf, sizeof(kMinimalTestTtf), 16.0f);

    EngineContext ctx;
    ctx.sdlRenderer = sdlRenderer;
    ctx.sceneRenderScale = 1.0f;
    registry.Set<EngineContext>(ctx);

    TextLabelComponent uiLbl{{0.0f, 0.0f}, 1, "AAA AAA", "test-16"};
    uiLbl.wrapWidth = 40;
    registry.CreateEntityWithBundle(UIRectComponent{10.0f, 10.0f, 300.0f, 160.0f, 1}, uiLbl);

    TextLabelComponent fixedLbl{{10.0f, 180.0f}, 1, "AAA AAA", "test-16"};
    fixedLbl.isFixed = true;
    registry.CreateEntityWithBundle(fixedLbl);

    registry.RegisterSystem<TextLabelComponent>(RenderTextSystem());
    registry.Update(0.016f);
    const auto& rq = registry.Get<RenderQueue>();
    const TextCommand* ui15 = FindTextCommandInYRange(rq, 5.0f, 60.0f);
    const TextCommand* nonUi15 = FindTextCommandInYRange(rq, 170.0f, 210.0f);
    Check(ui15 != nullptr && nonUi15 != nullptr, "1.5x emits both UI and non-UI TextCommands");
    if (ui15 != nullptr && nonUi15 != nullptr) {
      float texW = 0.0f;
      SDL_GetTextureSize(ui15->texture, &texW, nullptr);
      Check(std::abs(texW - ui15->destRect.w) < 0.05f, "1.5x UI text with 1x device scale matches logical texW");
      Check(ui15->destRect.h >= nonUi15->destRect.h * 1.5f * 1.6f,
            "1.5x UI wrapped text wraps onto 2+ lines (height scales >= 2.4x 1x height)");
      Check(ui15->destRect.w <= 62.0f, "1.5x UI wrapped width stays bounded near wrapWidth*1.5 (60)");
    }

    const float baseNonUiW = nonUi15 != nullptr ? nonUi15->destRect.w : 0.0f;
    const float baseNonUiH = nonUi15 != nullptr ? nonUi15->destRect.h : 0.0f;
    cfg.windowWidth = 1280;
    cfg.windowHeight = 720;
    registry.Get<CameraComponent>().viewport = {0.0f, 0.0f, 1280.0f, 720.0f};
    registry.Get<RenderQueue>().Clear();
    registry.Update(0.016f);
    const TextCommand* nonUi20At1xDev = FindTextCommandInYRange(rq, 170.0f, 210.0f);
    Check(nonUi20At1xDev != nullptr && nonUi20At1xDev->destRect.w == baseNonUiW,
          "Non-UI fixed text stays unscaled across UI window resize");

    registry.Get<EngineContext>().sceneRenderScale = 2.0f;
    registry.Get<RenderQueue>().Clear();
    registry.Update(0.016f);
    const TextCommand* ui20 = FindTextCommandInYRange(rq, 5.0f, 60.0f);
    Check(ui20 != nullptr, "2.0x emits UI TextCommand at 2x device scale");
    if (ui20 != nullptr) {
      float texW20 = 0.0f;
      SDL_GetTextureSize(ui20->texture, &texW20, nullptr);
      Check(ui20->destRect.h >= baseNonUiH * 2.0f * 1.6f,
            "2.0x UI text at 2x device scale stays wrapped (does not double-scale wrapWidth)");
      Check(ui20->destRect.w <= 82.0f, "2.0x wrapped UI width stays bounded near wrapWidth*2 (80)");
      Check(std::abs(texW20 - ui20->destRect.w * 2.0f) < 0.05f,
            "2.0x UI text with 2x device scale rasterizes at 2x texture pixels per logical px");
    }
  }

  if (sdlRenderer != nullptr) SDL_DestroyRenderer(sdlRenderer);
  if (surface != nullptr) SDL_DestroySurface(surface);
  TTF_Quit();
  SDL_Quit();
}

void TestFontStoreAndMeasureCacheLru() {
  std::cout << "[text-cache] FontStore::GetScaled & MeasureTextLabel bounded LRU without generation bump\n";
  SDL_Init(0);
  TTF_Init();
  {
    Registry registry;
    auto& am = registry.Set<AssetManager>(AssetManager{});
    am.AddFontFromMemory("lru-16", kMinimalTestTtf, sizeof(kMinimalTestTtf), 16.0f);
    const std::uint64_t baseGen = am.FontGeneration();

    TTF_Font* hot15 = am.GetFontScaled("lru-16", 1.50f);
    Check(hot15 != nullptr, "GetFontScaled returns valid scaled font at 1.50x");

    // Touch 270 distinct scaled copies (> 256 cap) while keeping 1.50x hot via re-access at 200.
    for (int i = 0; i < 270; ++i) {
      if (i == 200) {
        Check(am.GetFontScaled("lru-16", 1.50f) == hot15, "GetFontScaled 1.50x stays cached at step 200");
      }
      const float scale = 1.10f + 0.02f * static_cast<float>(i);
      Check(am.GetFontScaled("lru-16", scale) != nullptr, "GetFontScaled returns valid font during pressure sweep");
    }

    CheckEq(am.FontGeneration(), baseGen, "FontStore::GetScaled LRU eviction must not bump FontGeneration");
    Check(am.GetFontScaled("lru-16", 1.50f) == hot15, "Hot scaled font entry remains cached across LRU eviction");

    // Measure > 600 distinct strings through MeasureTextLabel, then verify font reload invalidates cleanly.
    TextLabelComponent lbl{{0.0f, 0.0f}, 1, "hot-measure", "lru-16"};
    const glm::vec2 baseMeasure = octarine::ui::MeasureTextLabel(&registry, lbl, 0, 1.50f);
    Check(baseMeasure.x > 0.0f && baseMeasure.y > 0.0f, "MeasureTextLabel produces positive bounds");

    for (int i = 0; i < 600; ++i) {
      lbl.text = "unique_str_" + std::to_string(i);
      const glm::vec2 m = octarine::ui::MeasureTextLabel(&registry, lbl, 0, 1.50f);
      Check(m.x > 0.0f, "MeasureTextLabel handles >512 unique strings");
    }

    // Reload "lru-16" at 2x base size -> FontGeneration increments -> MeasureTextLabel must not return stale size.
    am.AddFontFromMemory("lru-16", kMinimalTestTtf, sizeof(kMinimalTestTtf), 32.0f);
    Check(am.FontGeneration() > baseGen, "Font reload increments FontGeneration");
    lbl.text = "hot-measure";
    const glm::vec2 reloadedMeasure = octarine::ui::MeasureTextLabel(&registry, lbl, 0, 1.50f);
    Check(reloadedMeasure.x > baseMeasure.x * 1.5f, "MeasureTextLabel invalidates on font reload");
  }
  TTF_Quit();
  SDL_Quit();
}

void TestGlyphAtlasIntegerScaleAndRenderTextTwoLevelCache() {
  std::cout << "[text-cache] GlyphAtlas integer scaling & RenderTextSystem L1/L2 texture sharing + deferred retire\n";
  SDL_Init(0);
  TTF_Init();
  SDL_Surface* surface = SDL_CreateSurface(128, 128, SDL_PIXELFORMAT_RGBA32);
  SDL_Renderer* sdlRenderer = surface != nullptr ? SDL_CreateSoftwareRenderer(surface) : nullptr;
  Check(sdlRenderer != nullptr, "software SDL_Renderer created for glyph atlas & L2 cache test");

  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "octarine_text_cache_test";
  std::error_code ec;
  std::filesystem::remove_all(tmpDir, ec);
  std::filesystem::create_directories(tmpDir / "assets" / "atlases", ec);

  if (sdlRenderer != nullptr) {
    {
      std::ofstream ttfOut((tmpDir / "test.ttf").string(), std::ios::binary);
      ttfOut.write(reinterpret_cast<const char*>(kMinimalTestTtf), sizeof(kMinimalTestTtf));
    }
    {
      std::vector<unsigned char> pixels(std::size_t{8} * std::size_t{8} * std::size_t{4}, 255);
      Check(stbi_write_png((tmpDir / "assets" / "atlases" / "atlas-16.atlas.png").string().c_str(), 8, 8, 4,
                           pixels.data(), 32) != 0,
            "synthetic 8x8 atlas PNG written");
    }
    {
      std::ofstream luaOut((tmpDir / "assets" / "atlases" / "atlas-16.atlas.lua").string());
      luaOut << "return {\n"
             << "  size = 16,\n  atlas_width = 8,\n  atlas_height = 8,\n  line_skip = 16,\n"
             << "  glyphs = {\n";
      for (int cp = 32; cp <= 126; ++cp) {
        const float adv = (cp == 'B') ? 8.0f : 7.0f;
        luaOut << "    [" << cp << "] = { x=0, y=0, w=6, h=8, advance=" << adv << ", minx=0, miny=0 },\n";
      }
      luaOut << "  },\n}\n";
    }

    {
      std::ofstream iniOut((tmpDir / "config.ini").string());
      iniOut << "Title=TextCacheTest\nStartupScript=main.lua\n";
    }
    Registry registry;
    auto& cfg = registry.Set<GameConfig>(GameConfig{});
    Check(cfg.LoadConfigFromFile(tmpDir.string()), "LoadConfigFromFile sets temp asset path");
    cfg.SetBaseWidth(640);
    cfg.SetBaseHeight(360);
    cfg.windowWidth = 1280;  // 2.0x integer UI scale
    cfg.windowHeight = 720;

    CameraComponent cam;
    cam.viewport = {0.0f, 0.0f, 1280.0f, 720.0f};
    registry.Set<CameraComponent>(cam);
    registry.Set<RenderQueue>(RenderQueue(2048));

    auto& am = registry.Set<AssetManager>(AssetManager{});
    am.LoadGameConfig(cfg);
    am.SetDefaultScaleMode("pixelart");
    am.AddFont("atlas-16", "test.ttf", 16.0f);
    Check(am.GetGlyphAtlas("atlas-16") != nullptr, "GlyphAtlas sidecar loaded via AssetManager::AddFont");

    EngineContext ctx;
    ctx.sdlRenderer = sdlRenderer;
    ctx.sceneRenderScale = 1.0f;
    registry.Set<EngineContext>(ctx);

    // 1x, 2x, 3x pixelart atlas measurement vs 1.5x fractional TTF fallback
    TextLabelComponent lbl{{0.0f, 0.0f}, 1, "AB", "atlas-16"};
    const glm::vec2 m1 = octarine::ui::MeasureTextLabel(&registry, lbl, 0, 1.0f);
    const glm::vec2 m2 = octarine::ui::MeasureTextLabel(&registry, lbl, 0, 2.0f);
    const glm::vec2 m3 = octarine::ui::MeasureTextLabel(&registry, lbl, 0, 3.0f);
    CheckEq(m1.x, 15.0f, "1x GlyphAtlas MeasureTextLabel width is 7+8=15");
    CheckEq(m1.y, 16.0f, "1x GlyphAtlas MeasureTextLabel height is line_skip=16");
    CheckEq(m2.x, 30.0f, "2x pixelart GlyphAtlas MeasureTextLabel width scales cleanly to 30");
    CheckEq(m2.y, 32.0f, "2x pixelart GlyphAtlas MeasureTextLabel height scales cleanly to 32");
    CheckEq(m3.x, 45.0f, "3x pixelart GlyphAtlas MeasureTextLabel width scales cleanly to 45");

    // Two distinct UI entities sharing identical text "AB" at 2.0x UI scale must share one SDL_Texture*
    registry.CreateEntityWithBundle(UIRectComponent{10.0f, 10.0f, 100.0f, 40.0f, 1}, lbl);
    registry.CreateEntityWithBundle(UIRectComponent{10.0f, 80.0f, 100.0f, 40.0f, 1}, lbl);

    RenderTextSystem rts;
    auto rtsHandle = registry.RegisterSystem<TextLabelComponent>(std::move(rts));
    registry.Update(0.016f);

    const auto& rq = registry.Get<RenderQueue>();
    const TextCommand* cmd1 = FindTextCommandInYRange(rq, 5.0f, 60.0f);
    const TextCommand* cmd2 = FindTextCommandInYRange(rq, 75.0f, 130.0f);
    Check(cmd1 != nullptr && cmd2 != nullptr, "Both UI entities emit TextCommands");
    if (cmd1 != nullptr && cmd2 != nullptr) {
      Check(cmd1->texture == cmd2->texture, "Identical labels on separate entities share one L2 SDL_Texture*");
      CheckEq(cmd1->destRect.w, 30.0f, "2x pixelart UI GlyphAtlas label logical width matches measurement (30)");
      CheckEq(cmd1->destRect.h, 32.0f, "2x pixelart UI GlyphAtlas label logical height matches measurement (32)");
      float texW = 0.0f;
      float texH = 0.0f;
      SDL_GetTextureSize(cmd1->texture, &texW, &texH);
      CheckEq(texW, 15.0f, "2x pixelart UI GlyphAtlas composes 1x texture (texW=15) and upscales crisply on GPU");
      CheckEq(texH, 16.0f, "2x pixelart UI GlyphAtlas composes 1x texture (texH=16)");
    }

    // Overflow L2 (> kMaxContentCacheEntries unique strings) across multiple steps WITHOUT clearing
    // RenderQueue in between: evicted textures defer destruction in retired_textures_ until
    // RenderQueue::Clear() increments generation.
    const Entity swapEnt =
        registry.CreateEntityWithBundle(UIRectComponent{10.0f, 150.0f, 100.0f, 40.0f, 1},
                                        TextLabelComponent{{0.0f, 0.0f}, 1, "KeepAlive0", "atlas-16"});
    registry.Get<RenderQueue>().Clear();
    registry.Update(0.016f);
    CheckEq(rtsHandle.Func().RetiredTextureCount(), static_cast<std::size_t>(0),
            "No retired textures before L2 cache capacity is reached");

    auto& swapLbl = registry.GetComponent<TextLabelComponent>(swapEnt);
    constexpr int kOverflowIters = static_cast<int>(TextRenderCache::kMaxContentCacheEntries) + 28;
    constexpr int kLastClearIter = static_cast<int>(TextRenderCache::kMaxContentCacheEntries) - 24;
    for (int i = 1; i <= kOverflowIters; ++i) {
      swapLbl.text = "Evict_" + std::to_string(i);
      registry.Update(0.016f);
      if (i % 100 == 0 && i < kLastClearIter) {
        registry.Get<RenderQueue>().Clear();
      }
    }
    Check(rtsHandle.Func().RetiredTextureCount() > 0,
          "Evicted L2 textures defer destruction until RenderQueue::ClearGeneration advances");
    CheckEq(rtsHandle.Func().ContentCacheSize(), TextRenderCache::kMaxContentCacheEntries,
            "L2 content cache stays bounded at kMaxContentCacheEntries (1024) entries");

    registry.Get<RenderQueue>().Clear();
    registry.Update(0.016f);
    CheckEq(rtsHandle.Func().RetiredTextureCount(), static_cast<std::size_t>(0),
            "Deferred retired textures flush cleanly after RenderQueue::Clear advances generation");
  }

  std::filesystem::remove_all(tmpDir, ec);
  if (sdlRenderer != nullptr) SDL_DestroyRenderer(sdlRenderer);
  if (surface != nullptr) SDL_DestroySurface(surface);
  TTF_Quit();
  SDL_Quit();
}

struct TempDirGuard {
  std::filesystem::path dir;
  explicit TempDirGuard(const std::string& tag)
      : dir(std::filesystem::temp_directory_path() /
            (tag + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
    std::filesystem::create_directories(dir);
  }
  ~TempDirGuard() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
  TempDirGuard(const TempDirGuard&) = delete;
  TempDirGuard& operator=(const TempDirGuard&) = delete;
};

void WriteTempTextFile(const std::filesystem::path& path, const std::string& content) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

void WriteTinyPngTexture(const std::filesystem::path& path, uint8_t r, uint8_t g, uint8_t b, const uint8_t a) {
  std::filesystem::create_directories(path.parent_path());
  const uint8_t px[4] = {r, g, b, a};
  stbi_write_png(path.string().c_str(), 1, 1, 4, px, 4);
}

void BumpFileMtimeSeconds(const std::filesystem::path& path, const int seconds) {
  std::error_code ec;
  const auto cur = std::filesystem::last_write_time(path, ec);
  if (!ec) {
    std::filesystem::last_write_time(path, cur + std::chrono::seconds(seconds), ec);
  }
}

bool HasPngMagicHeader(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) return false;
  unsigned char sig[8] = {};
  in.read(reinterpret_cast<char*>(sig), sizeof(sig));
  if (in.gcount() != 8) return false;
  return sig[0] == 0x89 && sig[1] == 'P' && sig[2] == 'N' && sig[3] == 'G' && sig[4] == 0x0D && sig[5] == 0x0A &&
         sig[6] == 0x1A && sig[7] == 0x0A;
}

bool ReadPngDimensions(const std::filesystem::path& path, int& outW, int& outH) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) return false;
  unsigned char hdr[24] = {};
  in.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
  if (in.gcount() != 24) return false;
  const bool validSig = hdr[0] == 0x89 && hdr[1] == 'P' && hdr[2] == 'N' && hdr[3] == 'G' && hdr[4] == 0x0D &&
                        hdr[5] == 0x0A && hdr[6] == 0x1A && hdr[7] == 0x0A;
  const bool validIhdr = hdr[12] == 'I' && hdr[13] == 'H' && hdr[14] == 'D' && hdr[15] == 'R';
  if (!validSig || !validIhdr) return false;
  auto readBe32 = [](const unsigned char* p) -> int {
    return static_cast<int>((static_cast<unsigned int>(p[0]) << 24U) | (static_cast<unsigned int>(p[1]) << 16U) |
                            (static_cast<unsigned int>(p[2]) << 8U) | static_cast<unsigned int>(p[3]));
  };
  outW = readBe32(hdr + 16);
  outH = readBe32(hdr + 20);
  return outW > 0 && outH > 0;
}

void SetupUiTestRegistry(Registry& reg, sol::state& lua, LuaBindingContext& ctx,
                         const std::filesystem::path& projectDir, SDL_Renderer* sdlRenderer = nullptr) {
  lua.open_libraries(sol::lib::base, sol::lib::table, sol::lib::string, sol::lib::math);
  if (!std::filesystem::exists(projectDir / "config.ini")) {
    WriteTempTextFile(projectDir / "config.ini",
                      "Title=UITest\nStartupScript=main.lua\nBaseResolutionWidth=1280\nBaseResolutionHeight=720\n");
  }
  auto& cfg = reg.Set<GameConfig>(GameConfig{});
  static_cast<void>(cfg.LoadConfigFromFile(projectDir.string()));
  cfg.windowWidth = 1280;
  cfg.windowHeight = 720;

  auto& am = reg.Set<AssetManager>(AssetManager{});
  am.LoadGameConfig(cfg);
  am.SetDefaultScaleMode("linear");
  am.GetCatalog().ScanFilesystem(projectDir.string(), lua, cfg);

  EngineContext engCtx;
  engCtx.sdlRenderer = sdlRenderer;
  reg.Set<EngineContext>(engCtx);
  LuaModuleBinding<UIModule>::install(lua, ctx);
#ifndef OCTARINE_SHIPPED
  reg.Set<UIPreviewer>(UIPreviewer(&reg));
  LuaModuleBinding<DevModule>::install(lua, ctx);
#endif
}

void TestUiHotReloadImportsParamsAndDiagnostics() {
  std::cout << "[UIRuntime: hot-reload dynamic watches, Param re-seed, and syntax diagnostics]\n";
  TempDirGuard tmp("oct_ui_hotreload_test");
  const auto mainOxml = tmp.dir / "assets/ui/main.oxml";
  const auto subOxml = tmp.dir / "assets/ui/sub.oxml";
  const auto themeOss = tmp.dir / "assets/ui/theme.oss";

  WriteTempTextFile(mainOxml, R"(
    <OXML>
      <Param name="title" default="InitTitle" />
      <Param name="sub" default="InitSub" />
      <Canvas width="800" height="600">
        <Label id="lbl_title" ref="lbl_title" text="{title}" />
        <Label id="lbl_sub" ref="lbl_sub" text="{sub}" />
      </Canvas>
    </OXML>
  )");
  WriteTempTextFile(subOxml, R"(<Panel id="sub_box"><Label text="Sub" /></Panel>)");
  WriteTempTextFile(themeOss, R"(#lbl_title { color: #ffffff; })");

  sol::state lua;
  Registry reg;
  TestUiBindingContext bindCtx(&reg);
  SetupUiTestRegistry(reg, lua, bindCtx, tmp.dir);
  auto& rt = reg.Get<UIRuntime>();

  const auto mountRes = lua.safe_script(R"(
    local v = ui.mount("main.oxml", { params = { title = "CustomTitle" } })
    assert(v ~= nil and v.root ~= nil, "view mounted")
    _G.mounted_view = v
    _G.root_entity = v.root
  )");
  Check(mountRes.valid(), "main.oxml mounted with param override");
  const Entity firstRoot = lua["root_entity"].get<Entity>();
  const auto viewId = rt.FindViewIdByRoot(firstRoot);
  Check(viewId.has_value() && *viewId != 0 && rt.IsViewMounted(*viewId), "mounted view id lookup succeeds");
  CheckEq(rt.GetDiagnostics().lastParseOk, true, "initial mount diagnostics lastParseOk is true");

  // Edit main.oxml to add <Style> + <Use> imports and change default Param; keep caller override intact.
  WriteTempTextFile(mainOxml, R"(
    <OXML>
      <Style src="theme.oss" />
      <Use name="SubBox" src="sub.oxml" />
      <Param name="title" default="ChangedDefault" />
      <Param name="sub" default="UpdatedSubDefault" />
      <Canvas width="800" height="600">
        <Label id="lbl_title" ref="lbl_title" text="{title}" />
        <Label id="lbl_sub" ref="lbl_sub" text="{sub}" />
        <SubBox />
      </Canvas>
    </OXML>
  )");
  BumpFileMtimeSeconds(mainOxml, 2);
  rt.PollHotReload(1.0f, 0.0f);

  const auto& diagAfterImport = rt.GetDiagnostics();
  Check(diagAfterImport.lastParseOk, "hot-reload adding <Style> and <Use> succeeds");
  Check(diagAfterImport.reloadCount >= 1U, "reloadCount incremented on hot-reload");
  CheckEq(diagAfterImport.watchedFiles.size(), size_t{3},
          "watchedFiles dynamically expanded to main.oxml, theme.oss, and sub.oxml");
  const Entity reloadedTitle = lua["mounted_view"]["refs"]["lbl_title"]["entity"].get<Entity>();
  const Entity reloadedSub = lua["mounted_view"]["refs"]["lbl_sub"]["entity"].get<Entity>();
  CheckEq(reg.GetComponent<TextLabelComponent>(reloadedTitle).text, std::string("CustomTitle"),
          "caller override preserved across reload");
  CheckEq(reg.GetComponent<TextLabelComponent>(reloadedSub).text, std::string("UpdatedSubDefault"),
          "non-overridden Param re-seeded to new default");

  // Corrupt sub.oxml -> reload must fail gracefully, report file/error, and keep previous view alive.
  const Entity activeBeforeErr = lua["mounted_view"]["root"].get<Entity>();
  WriteTempTextFile(subOxml, R"(<Panel id="sub_box"><Label text="Broken")");
  BumpFileMtimeSeconds(subOxml, 4);
  rt.PollHotReload(1.0f, 0.0f);

  const auto& diagErrXml = rt.GetDiagnostics();
  Check(!diagErrXml.lastParseOk, "malformed <Use> XML sets lastParseOk = false");
  Check(!diagErrXml.lastError.empty(), "malformed <Use> XML records non-empty lastError");
  Check(diagErrXml.lastErrorFile.find("sub.oxml") != std::string::npos, "lastErrorFile identifies broken sub.oxml");
  Check(reg.IsAlive(activeBeforeErr), "previous valid UI tree remains alive after XML hot-reload error");

  // Fix sub.oxml and recover cleanly via PollHotReload, then corrupt theme.oss.
  WriteTempTextFile(subOxml, R"(<Panel id="sub_box"><Label text="Recovered" /></Panel>)");
  BumpFileMtimeSeconds(subOxml, 6);
  rt.PollHotReload(1.0f, 0.0f);
  Check(rt.GetDiagnostics().lastParseOk, "hot-reload recovers cleanly after fixing broken watched sub.oxml");

  const Entity activeBeforeOssErr = lua["mounted_view"]["root"].get<Entity>();
  WriteTempTextFile(themeOss, R"(#lbl_title { color: )");
  BumpFileMtimeSeconds(themeOss, 8);
  rt.PollHotReload(1.0f, 0.0f);

  const auto& diagErrOss = rt.GetDiagnostics();
  Check(!diagErrOss.lastParseOk, "malformed imported .oss sets lastParseOk = false");
  Check(diagErrOss.lastErrorFile.find("theme.oss") != std::string::npos, "lastErrorFile identifies broken theme.oss");
  Check(reg.IsAlive(activeBeforeOssErr), "previous valid UI tree survives .oss parse failure");

  // Malformed root OXML during reload fails gracefully, preserves entity tree, and recovers.
  WriteTempTextFile(themeOss, R"(#lbl_title { color: #ffffff; })");
  BumpFileMtimeSeconds(themeOss, 10);
  WriteTempTextFile(mainOxml, R"(<OXML><Canvas><Label text="BrokenRoot")");
  BumpFileMtimeSeconds(mainOxml, 10);
  rt.PollHotReload(1.0f, 0.0f);
  Check(!rt.GetDiagnostics().lastParseOk, "malformed root .oxml sets lastParseOk = false");
  Check(reg.IsAlive(activeBeforeOssErr), "previous valid UI tree survives root .oxml parse failure");

  // Missing <Style> / <Use> imports also record error cleanly without crashing.
  WriteTempTextFile(mainOxml,
                    R"(<OXML><Style src="no_such.oss" /><Use name="Bad" src="no_such.oxml" /><Canvas /></OXML>)");
  BumpFileMtimeSeconds(mainOxml, 12);
  rt.PollHotReload(1.0f, 0.0f);
  Check(!rt.GetDiagnostics().lastParseOk, "missing <Style>/<Use> import sets lastParseOk = false");

  // Direct mount of malformed XML also records error diagnostics.
  Check(lua.safe_script(R"(assert(ui.mount("<Canvas><Label") == nil))").valid(),
        "ui.mount returns nil on malformed inline XML");
  Check(!rt.GetDiagnostics().lastParseOk, "failed ui.mount records diagnostics error");
}

void TestUiRuntimeAutoAssetAcquireAndRelease() {
  std::cout << "[UIRuntime: auto asset acquire/release across mount, reload, unmount]\n";
  SDL_Init(0);
  TTF_Init();
  SDL_Surface* surface = SDL_CreateSurface(64, 64, SDL_PIXELFORMAT_RGBA32);
  SDL_Renderer* sdlRenderer = surface != nullptr ? SDL_CreateSoftwareRenderer(surface) : nullptr;
  Check(sdlRenderer != nullptr, "software SDL_Renderer created for UI auto-asset test");

  if (sdlRenderer != nullptr) {
    TempDirGuard tmp("oct_ui_assets_test");
    WriteTinyPngTexture(tmp.dir / "assets/images/tex_a.png", 255, 0, 0, 255);
    WriteTinyPngTexture(tmp.dir / "assets/images/tex_b.png", 0, 255, 0, 255);
    {
      std::filesystem::create_directories(tmp.dir / "assets/fonts");
      std::ofstream ttfOut((tmp.dir / "assets/fonts/uifont.ttf").string(), std::ios::binary);
      ttfOut.write(reinterpret_cast<const char*>(kMinimalTestTtf), sizeof(kMinimalTestTtf));
    }
    const auto viewPath = tmp.dir / "assets/ui/assets_view.oxml";
    WriteTempTextFile(viewPath, R"(
      <Canvas width="640" height="480">
        <Image sprite="tex_a" width="32" height="32" />
        <Label font="uifont-16" text="Hi" />
      </Canvas>
    )");

    {
      sol::state lua;
      Registry reg;
      TestUiBindingContext bindCtx(&reg);
      SetupUiTestRegistry(reg, lua, bindCtx, tmp.dir, sdlRenderer);
      auto& am = reg.Get<AssetManager>();
      auto& rt = reg.Get<UIRuntime>();

      CheckEq(am.RefCount("tex_a"), 0, "tex_a initially unloaded (refcount 0)");
      const auto res = lua.safe_script(R"(_G.v = ui.mount("assets_view.oxml"))");
      Check(res.valid(), "assets_view.oxml mounted");
      CheckEq(am.RefCount("tex_a"), 1, "tex_a auto-acquired on mount (refcount 1)");
      Check(am.GetTexture("tex_a") != nullptr, "tex_a SDL_Texture resident");
      CheckEq(am.RefCount("uifont-16"), 1, "uifont-16 auto-acquired on mount (refcount 1)");
      Check(am.GetFont("uifont-16") != nullptr, "uifont-16 TTF_Font resident");

      WriteTempTextFile(viewPath, R"(
        <Canvas width="640" height="480">
          <Image sprite="tex_b" width="32" height="32" />
          <Label font="uifont-16" text="Hi" />
        </Canvas>
      )");
      BumpFileMtimeSeconds(viewPath, 2);
      rt.PollHotReload(1.0f, 0.0f);

      CheckEq(am.RefCount("tex_b"), 1, "tex_b acquired after reload swap");
      CheckEq(am.RefCount("tex_a"), 0, "tex_a released after reload swap");
      CheckEq(am.RefCount("uifont-16"), 1, "shared uifont-16 stays at refcount 1 across reload");

      const auto unmountRes = lua.safe_script(R"(_G.v:unmount(); _G.v = nil)");
      Check(unmountRes.valid(), "view unmounted cleanly");
      CheckEq(am.RefCount("tex_b"), 0, "tex_b released on view unmount");
      CheckEq(am.RefCount("uifont-16"), 0, "uifont-16 released on view unmount");
    }
    SDL_DestroyRenderer(sdlRenderer);
  }
  if (surface != nullptr) {
    SDL_DestroySurface(surface);
  }
  TTF_Quit();
  SDL_Quit();
}

void TestStage12NestedObservableAndSetPathValue() {
  std::cout << "[Stage 1.2: Nested observable propagation & missing SetPathValue intermediates]\n";
  sol::state lua;
  Registry reg;
  lua.open_libraries(sol::lib::base, sol::lib::table, sol::lib::string);
  GameConfig cfg{};
  cfg.windowWidth = 640;
  cfg.windowHeight = 480;
  reg.Set<GameConfig>(cfg);
  UIRuntime uiRuntime(&lua, &reg, nullptr);
  sol::table uiTbl = lua.create_table();
  uiRuntime.InstallLuaFunctions(uiTbl);
  lua["ui"] = uiTbl;

  const auto res = lua.safe_script(R"(
    _G.child_obs = ui.observable({ label = "Initial" })
    _G.parent_obs = ui.observable({ nested = _G.child_obs })
    _G.parent_obs.nested = _G.child_obs
    assert(#(_G.child_obs.__listeners) == 1, "zero duplicate forwarding subscriptions on re-assign")
    _G.view = ui.mount([[
      <Canvas width="400" height="200">
        <Label ref="lbl" text="{nested.label}" />
        <Toggle ref="tog" bind-value="deep.audio.muted" width="80" height="28" />
      </Canvas>
    ]], { context = _G.parent_obs })
    _G.child_obs.label = "Updated"
    assert(_G.view.refs.lbl:get_text() == "Updated", "already-observable child mutation propagated to view")
    -- Mutual observable cycle must not overflow C stack
    local cyc_a = ui.observable({ x = 1 })
    local cyc_b = ui.observable({ y = 2 })
    cyc_a.other = cyc_b
    cyc_b.other = cyc_a
    cyc_a.x = 3
  )",
                                   sol::script_pass_on_error);
  Check(res.valid(), "nested already-observable child propagates to parent view");
  const Entity togEnt = lua["view"]["refs"]["tog"]["entity"].get<Entity>();
  Check(reg.HasComponent<UIButtonComponent>(togEnt), "Toggle mounted cleanly");
  reg.GetComponent<UIButtonComponent>(togEnt).clickFunction();
  const auto checkRes = lua.safe_script(R"(
    assert(type(_G.parent_obs.deep) == "table" and _G.parent_obs.deep.audio.muted == true,
           "SetPathValue created missing intermediate sub-tables")
  )",
                                        sol::script_pass_on_error);
  Check(checkRes.valid(), "SetPathValue creates missing intermediate sub-tables cleanly");
}

#ifndef OCTARINE_SHIPPED
void TestUiPreviewerCatalogIsolationAndDevLua() {
  std::cout << "[UIPreviewer & dev.* Lua API: discovery, isolation, callback log, inline mount]\n";
  TempDirGuard tmp("oct_ui_preview_lua_test");
  WriteTempTextFile(tmp.dir / "assets/ui/panel.oxml", R"(
    <Canvas width="400" height="300" layer="50">
      <Button id="btn_go" ref="btn_go" width="120" height="40" on-click="on_test_click" />
    </Canvas>
  )");

  sol::state lua;
  Registry reg;
  TestUiBindingContext bindCtx(&reg);
  SetupUiTestRegistry(reg, lua, bindCtx, tmp.dir);
  auto& cfg = reg.Get<GameConfig>();
  auto& previewer = reg.Get<UIPreviewer>();

  // Mount a non-preview background HUD view first.
  const auto mountHudRes = lua.safe_script(R"(
    _G.bg_hud = ui.mount('<Canvas width="200" height="100" layer="20"><Button id="bg_btn" ref="bg_btn" width="80" height="30" /></Canvas>')
    local views = dev.list_ui_views()
    assert(#views == 1 and views[1].id == "panel.oxml", "dev.list_ui_views lists catalog .oxml")
  )",
                                           sol::script_pass_on_error);
  Check(mountHudRes.valid(), "background HUD mounted and dev.list_ui_views returned panel.oxml");
  const Entity bgBtn = lua["bg_hud"]["refs"]["bg_btn"]["entity"].get<Entity>();
  Check(!reg.GetComponent<UIFocusComponent>(bgBtn).isInert, "background HUD starts non-inert");

  Check(lua.safe_script(R"(assert(dev.preview_ui("panel.oxml") == true))").valid(),
        "dev.preview_ui mounts catalog view");
  Check(previewer.IsActive() && !previewer.IsInline(), "previewer reports active file preview");

  // Exercise isolation and fallback controller callback logging.
  previewer.ClearCallbackEvents();
  const Entity previewRoot = previewer.ActiveRootEntity();
  Check(reg.IsAlive(previewRoot), "preview root entity is alive");
  previewer.SetIsolatedMode(true);
  Check(previewer.IsIsolatedMode(), "SetIsolatedMode(true) activates isolation");
  Check(cfg.GetEngineOptions().isPaused, "isolation pauses simulation");
  Check(reg.GetComponent<UIFocusComponent>(bgBtn).isInert, "isolation sets background HUD inert");
  Check(reg.GetComponent<UICanvasComponent>(previewRoot).baseLayer > 20,
        "isolation elevates preview baseLayer above background canvas");

  const sol::table pinnedView = lua.registry()["__octarine_preview_pin"];
  Check(pinnedView.valid(), "preview view table pinned in Lua registry");
  const Entity btnGo = pinnedView["refs"]["btn_go"]["entity"].get<Entity>();
  Check(reg.HasComponent<UIButtonComponent>(btnGo), "preview button entity resolved via refs");
  const auto& btnComp = reg.GetComponent<UIButtonComponent>(btnGo);
  Check(btnComp.clickFunction.valid(), "preview button wired fallback clickFunction");
  if (btnComp.clickFunction.valid()) {
    const auto cbCall = btnComp.clickFunction();
    Check(cbCall.valid(), "fallback controller callback invocation succeeded");
  }
  Check(!previewer.RecentCallbackEvents().empty() &&
            previewer.RecentCallbackEvents().back().find("on_test_click") != std::string::npos,
        "callback log recorded on_test_click event");
  previewer.ClearCallbackEvents();
  Check(previewer.RecentCallbackEvents().empty(), "ClearCallbackEvents cleared event history");

  // Inline preview + reload + unmount restores pause & background HUD inert state.
  const auto inlineRes = lua.safe_script(R"(
    assert(dev.preview_inline_ui('<Panel id="inl"><Label text="Hello" /></Panel>', '#inl { width: 120px; height: 40px; }') == true)
    assert(dev.reload_preview_ui() == true)
    local issues = dev.audit_ui()
    assert(type(issues) == "table", "dev.audit_ui returns table")
    local json = dev.audit_ui_json()
    assert(type(json) == "string" and json:find("issue_count") ~= nil, "dev.audit_ui_json returns JSON")
  )");
  Check(inlineRes.valid(), "dev.preview_inline_ui, reload_preview_ui, audit_ui, and audit_ui_json succeeded");
  Check(previewer.IsActive() && previewer.IsInline(), "inline preview active after dev.preview_inline_ui");

  Check(lua.safe_script("dev.unmount_preview_ui()").valid(), "dev.unmount_preview_ui ran cleanly");
  Check(!previewer.IsActive(), "previewer inactive after unmount");
  Check(!cfg.GetEngineOptions().isPaused, "unmount restores unpaused state");
  Check(!reg.GetComponent<UIFocusComponent>(bgBtn).isInert, "unmount restores background HUD inert=false");
}

void TestUiPreviewerAuditRulesAndBackdrops() {
  std::cout << "[UIPreviewer: deterministic layout audit rules, JSON export, & backdrop emission]\n";
  SDL_Init(0);
  TTF_Init();
  {
    Registry reg;
    auto& cfg = reg.Set<GameConfig>(GameConfig{});
    cfg.windowWidth = 800;
    cfg.windowHeight = 600;
    CameraComponent cam;
    cam.viewport = {0.0f, 0.0f, 800.0f, 600.0f};
    reg.Set<CameraComponent>(cam);
    auto& am = reg.Set<AssetManager>(AssetManager{});
    am.AddFontFromMemory("audit-16", kMinimalTestTtf, sizeof(kMinimalTestTtf), 16.0f);
    reg.Set<RenderQueue>(RenderQueue(256));

    const Entity root = reg.CreateEntity();
    UICanvasComponent canvas;
    canvas.isFixed = true;
    canvas.baseLayer = 100;
    reg.AddComponent(root, canvas);
    reg.AddComponent(root, UIRectComponent{0.0f, 0.0f, 800.0f, 600.0f, 100});

    // 1. zero_size_visible + missing_focus_feedback on visible zero-size focusable widget.
    const Entity zeroBtn = reg.CreateEntity();
    reg.SetParent(zeroBtn, root);
    reg.AddComponent(zeroBtn, UIRectComponent{10.0f, 10.0f, 10.0f, 10.0f, 101});
    SquarePrimitiveComponent sq;
    sq.color.r = 255;
    sq.color.a = 255;
    reg.AddComponent(zeroBtn, sq);
    UIFocusComponent focusComp;
    focusComp.isFocusable = true;
    reg.AddComponent(zeroBtn, focusComp);

    // 2. viewport_overflow (and clipped child that must NOT trigger viewport_overflow).
    const Entity overBox = reg.CreateEntity();
    reg.SetParent(overBox, root);
    reg.AddComponent(overBox, UIRectComponent{760.0f, 10.0f, 840.0f, 50.0f, 101});

    const Entity clipParent = reg.CreateEntity();
    reg.SetParent(clipParent, root);
    reg.AddComponent(clipParent, UIRectComponent{10.0f, 10.0f, 100.0f, 100.0f, 101});
    reg.AddComponent(clipParent, UIClipComponent{});
    const Entity clippedChild = reg.CreateEntity();
    reg.SetParent(clippedChild, clipParent);
    reg.AddComponent(clippedChild, UIRectComponent{760.0f, 10.0f, 840.0f, 50.0f, 102});

    // 3. text_overflow in a tiny box.
    const Entity tightLbl = reg.CreateEntity();
    reg.SetParent(tightLbl, root);
    reg.AddComponent(tightLbl, UIRectComponent{10.0f, 50.0f, 20.0f, 62.0f, 101});
    reg.AddComponent(tightLbl, TextLabelComponent{{0.0f, 0.0f}, 1, "WWWWWWWWWW", "audit-16"});

    // 4. sibling_overlap inside a UIFlexComponent container on the same layer.
    const Entity flexRow = reg.CreateEntity();
    reg.SetParent(flexRow, root);
    reg.AddComponent(flexRow, UIRectComponent{10.0f, 100.0f, 200.0f, 160.0f, 101});
    reg.AddComponent(flexRow, UIFlexComponent{});
    const Entity s1 = reg.CreateEntity();
    reg.SetParent(s1, flexRow);
    reg.AddComponent(s1, UIRectComponent{10.0f, 100.0f, 80.0f, 140.0f, 102});
    const Entity s2 = reg.CreateEntity();
    reg.SetParent(s2, flexRow);
    reg.AddComponent(s2, UIRectComponent{50.0f, 100.0f, 120.0f, 140.0f, 102});

    UIPreviewer previewer(&reg);
    const auto issues = previewer.AuditLayout();
    auto hasCode = [&](const std::string& code) {
      return std::ranges::any_of(issues, [&](const auto& it) { return it.code == code; });
    };
    Check(hasCode("zero_size_visible"), "AuditLayout flags zero_size_visible");
    Check(hasCode("viewport_overflow"), "AuditLayout flags viewport_overflow");
    Check(hasCode("text_overflow"), "AuditLayout flags text_overflow");
    Check(hasCode("sibling_overlap"), "AuditLayout flags sibling_overlap");
    Check(hasCode("missing_focus_feedback"), "AuditLayout flags missing_focus_feedback");

    int viewportOverflowCount = 0;
    for (const auto& it : issues) {
      if (it.code == "viewport_overflow") ++viewportOverflowCount;
    }
    CheckEq(viewportOverflowCount, 1, "AuditLayout ignores overflowing descendants inside UIClipComponent");

    const std::string json = previewer.AuditLayoutJson();
    Check(json.find("\"issue_count\"") != std::string::npos && json.find("\"sibling_overlap\"") != std::string::npos,
          "AuditLayoutJson serializes structured issue list");

    // Backdrop & RenderWhenPaused verification (1 backdrop quad + 1 square primitive quad = 2).
    auto& rq = reg.Get<RenderQueue>();
    previewer.SetBackdropMode(PreviewBackdropMode::DarkSlate);
    previewer.RenderWhenPaused(reg);
    CheckEq(rq.Size(), size_t{2}, "RenderWhenPaused emits DarkSlate backdrop quad plus UI square");

    previewer.SetBackdropMode(PreviewBackdropMode::LightGray);
    previewer.RenderWhenPaused(reg);
    CheckEq(rq.Size(), size_t{2}, "RenderWhenPaused emits LightGray backdrop quad plus UI square");

    previewer.SetBackdropMode(PreviewBackdropMode::Checkerboard);
    previewer.RenderWhenPaused(reg);
    Check(rq.Size() > 1U && rq.Size() <= 256U, "RenderWhenPaused emits Checkerboard pattern within queue bounds");

    previewer.SetBackdropMode(PreviewBackdropMode::SceneOverlay);
    Check(!previewer.ShouldRenderWhilePaused(), "SceneOverlay inactive previewer does not override paused render");
  }
  TTF_Quit();
  SDL_Quit();
}

void TestUiPreviewerHeadlessGameCliCaptureAndDispatch() {
  std::cout << "[Game & DevListen: headless -m ui-preview, PNG capture, & OpCode::Capture]\n";
  TempDirGuard tmp("oct_ui_game_cli_test");
  WriteTempTextFile(tmp.dir / "config.ini",
                    "Title=UIPreviewTest\nStartupScript=scripts/main.lua\n"
                    "BaseResolutionWidth=320\nBaseResolutionHeight=240\n"
                    "DefaultWindowWidth=320\nDefaultWindowHeight=240\n");
  WriteTempTextFile(tmp.dir / "scripts/main.lua", R"(error("Startup script must not execute in ui-preview mode"))");
  WriteTempTextFile(tmp.dir / "assets/ui/hud.oxml", R"(
    <Canvas width="320" height="240">
      <Panel id="card" width="200" height="80" background="#2b303bff">
        <Label id="hp_lbl" text="HP: {hp}" />
      </Panel>
    </Canvas>
  )");
  WriteTempTextFile(tmp.dir / "scripts/mock_hud.lua", R"(return { context = { hp = 85 } })");

  const auto cliPngPath = tmp.dir / "out/cli_capture.png";
  const auto auditJsonPath = tmp.dir / "out/cli_audit.json";
  const auto dispatchPngPath = tmp.dir / "out/dispatch_capture.png";
  std::filesystem::create_directories(tmp.dir / "out");

  {
    auto game = std::make_unique<Game>();
    game->SetHeadless(true);
    game->SetStartupMode("ui-preview");
    game->SetUiPreviewOptions("hud.oxml", "scripts/mock_hud.lua", 320, 240, cliPngPath.string(),
                              auditJsonPath.string());
    Check(game->Initialize(tmp.dir.string()), "headless Game initializes in -m ui-preview without running main.lua");
    for (int f = 0; f < 3; ++f) {
      game->StepTicks(1);
    }

    auto* previewer = game->GetRegistry()->TryGet<UIPreviewer>();
    Check(previewer != nullptr && previewer->IsActive(), "UIPreviewer automatically mounted hud.oxml");
    Check(previewer != nullptr && previewer->IsIsolatedMode(), "ui-preview session isolates canvas by default");
    Check(std::filesystem::exists(cliPngPath) && HasPngMagicHeader(cliPngPath),
          "one-shot --ui-capture wrote valid lossless PNG image");
    Check(std::filesystem::exists(auditJsonPath), "one-shot --ui-audit-json wrote layout audit JSON file");

    // Verify DevListen OpCode::Capture round-trip through MakeEngineCommandHandler.
    const auto handler = octarine::dev::MakeEngineCommandHandler(*game->GetRegistry(), game->GetLua(), game.get());
    std::uint32_t replyOp = 0;
    std::string replyBody;
    const std::string emptyReq;
    handler(octarine::dev::OpCode::Capture, {emptyReq.begin(), emptyReq.end()}, replyOp, replyBody);
    Check(!replyBody.empty() && replyBody[0] == 0, "OpCode::Capture rejects empty output path");

    const std::string pngReq = dispatchPngPath.string();
    replyBody.clear();
    handler(octarine::dev::OpCode::Capture, {pngReq.begin(), pngReq.end()}, replyOp, replyBody);
    Check(!replyBody.empty() && replyBody[0] == 1, "OpCode::Capture returns ok status on valid .png path");
    Check(std::filesystem::exists(dispatchPngPath) && HasPngMagicHeader(dispatchPngPath),
          "OpCode::Capture wrote valid lossless PNG via Game::CaptureFrameToFile");

    const std::string wsReq = "   \r\n";
    replyBody.clear();
    handler(octarine::dev::OpCode::Capture, {wsReq.begin(), wsReq.end()}, replyOp, replyBody);
    Check(!replyBody.empty() && replyBody[0] == 0, "OpCode::Capture rejects whitespace-only path");

    const std::string badDirReq = "/nonexistent_oct_capture_dir_xyz/fail.png";
    replyBody.clear();
    handler(octarine::dev::OpCode::Capture, {badDirReq.begin(), badDirReq.end()}, replyOp, replyBody);
    Check(!replyBody.empty() && replyBody[0] == 0, "OpCode::Capture reports failure on unwritable path");

    const auto nullHandler = octarine::dev::MakeEngineCommandHandler(*game->GetRegistry(), game->GetLua(), nullptr);
    replyBody.clear();
    nullHandler(octarine::dev::OpCode::Capture, {pngReq.begin(), pngReq.end()}, replyOp, replyBody);
    Check(!replyBody.empty() && replyBody[0] == 0, "OpCode::Capture rejects null Game pointer");

    game->Destroy();
  }

  // Second headless session: auto-selects catalog view (empty target), paused preview render, and RequestCapture.
  const auto panelPngPath = tmp.dir / "out/panel_capture.png";
  {
    auto game2 = std::make_unique<Game>();
    game2->SetHeadless(true);
    game2->SetStartupMode("ui-preview");
    game2->SetUiPreviewOptions(Game::UiPreviewCliOptions{});
    Check(game2->Initialize(tmp.dir.string()), "headless ui-preview initializes with empty --ui-file");
    game2->StepTicks(1);

    auto* p2 = game2->GetRegistry()->TryGet<UIPreviewer>();
    Check(p2 != nullptr && p2->IsActive(), "empty --ui-file auto-selects first catalog view");
    game2->SetPaused(true);
    if (p2 != nullptr) {
      p2->RequestCapture(panelPngPath.string());
    }
    game2->StepTicks(1);
    Check(std::filesystem::exists(panelPngPath) && HasPngMagicHeader(panelPngPath),
          "paused UI preview + RequestCapture wrote lossless PNG");
    Check(p2 != nullptr && p2->LastCaptureStatus().starts_with("Saved "),
          "RequestCapture updated LastCaptureStatus cleanly");
    game2->Destroy();
  }
}

void TestUiPreviewCliFlagParsing() {
  std::cout << "[Game: UI preview CLI flag parsing]\n";
  Game::UiPreviewCliOptions opts{};
  bool consumed = false;
  bool parseErr = false;

  Check(!Game::TryConsumeUiPreviewFlag("--unrelated", "foo", true, opts, consumed, parseErr),
        "non-preview flag returns false");
  Check(!consumed && !parseErr, "non-preview flag leaves state untouched");

  Check(Game::TryConsumeUiPreviewFlag("--ui-file", "", false, opts, consumed, parseErr) && parseErr,
        "missing flag value reports parseErr");
  Check(Game::TryConsumeUiPreviewFlag("--ui-file", "hud.oxml", true, opts, consumed, parseErr) && consumed && !parseErr,
        "--ui-file parsed");
  Check(Game::TryConsumeUiPreviewFlag("--ui-mock", "mock.lua", true, opts, consumed, parseErr) && consumed && !parseErr,
        "--ui-mock parsed");
  Check(Game::TryConsumeUiPreviewFlag("--ui-size", "1280x800", true, opts, consumed, parseErr) && consumed && !parseErr,
        "--ui-size valid WxH parsed");
  CheckEq(opts.width, 1280, "ui-size width == 1280");
  CheckEq(opts.height, 800, "ui-size height == 800");

  Check(Game::TryConsumeUiPreviewFlag("--ui-size", "badsize", true, opts, consumed, parseErr) && parseErr,
        "invalid --ui-size format reports parseErr");
  Check(Game::TryConsumeUiPreviewFlag("--ui-size", "-10x20", true, opts, consumed, parseErr) && parseErr,
        "non-positive --ui-size reports parseErr");
  Check(Game::TryConsumeUiPreviewFlag("--ui-size", "abcxdef", true, opts, consumed, parseErr) && parseErr,
        "non-numeric --ui-size reports parseErr");

  Check(Game::TryConsumeUiPreviewFlag("--ui-capture", "out.png", true, opts, consumed, parseErr) && !parseErr,
        "--ui-capture parsed");
  Check(Game::TryConsumeUiPreviewFlag("--ui-audit-json", "out.json", true, opts, consumed, parseErr) && !parseErr,
        "--ui-audit-json parsed");
  Check(opts.HasAnyTrigger(), "HasAnyTrigger true when file/capture/audit set");
}

void TestStage12OxmlContractInspection() {
  std::cout << "[Stage 1.2: OxmlContract AST, scope chain, <Use>/<Slot>, ops, & unsupported attrs]\n";
  const std::string mainXml = R"oxml(
    <OXML>
      <Param name="heading" default="Overview" />
      <Param name="toggle_flag" default="false" />
      <Use name="Card" src="card.oxml" />
      <Use name="CycleA" src="cycle_a.oxml" />
      <Canvas width="800" height="600">
        <Panel ref="main_panel" if="{!is_hidden && score >= 10 || #tags > 0}">
          <Label text="{heading}: {player_tag}" style="color: {accent_hex}" />
          <Image sprite="{badge_tex}" width="32" height="32" />
          <ProgressBar value="{cur_val / max_val}" width="180" height="16" />
          <ProgressBar value="{standalone_pct}" width="180" height="16" />
          <Slider min="10" max="50" step="5" bind-value="speed_val" width="180" height="24" />
          <Toggle bind-value="toggle_flag" on-change="on_flag_changed" width="120" height="28" />
          <RadioGroup bind-value="mode_opt">
            <RadioButton value="solo" text="Solo" width="80" height="28" />
            <RadioButton value="coop" text="Coop" width="80" height="28" />
          </RadioGroup>
          <Row each="entry, idx in rows" text="{entry.title}" visible="{!entry.locked && idx > 0}">
            <Label each="cell in entry.cells" text="{cell.label}" />
            <Button on-click="pick_entry(entry)" on-blur="bad_blur" onclick="bad_case" text="Go" />
          </Row>
          <Card title="{card_heading}" disabled="{card_disabled}">
            <Label slot="body" text="{slot_body_text}" />
          </Card>
          <CycleA />
        </Panel>
      </Canvas>
    </OXML>
  )oxml";

  const std::string cardXml = R"(
    <OXML>
      <Param name="title" default="Card" />
      <Column>
        <Label text="{title} - {shared_ctx_val}" />
        <Label if="{disabled}" text="Off" />
        <Slot name="body"><Label text="{unused_fallback}" /></Slot>
        <Slot name="footer"><Label text="{used_fallback}" /></Slot>
      </Column>
    </OXML>
  )";
  const std::string cycleAXml = R"(<OXML><Use name="CycleB" src="cycle_b.oxml" /><Column><CycleB /></Column></OXML>)";
  const std::string cycleBXml = R"(<OXML><Use name="CycleA" src="cycle_a.oxml" /><Column><CycleA /></Column></OXML>)";

  const auto parsed = OxmlParser::Parse(mainXml);
  Check(parsed.ok, "Stage 1.2 contract test XML parsed");
  auto resolveUse = [&](const std::string& src) -> std::optional<OxmlDocument> {
    if (src == "card.oxml") return OxmlParser::Parse(cardXml).document;
    if (src == "cycle_a.oxml") return OxmlParser::Parse(cycleAXml).document;
    if (src == "cycle_b.oxml") return OxmlParser::Parse(cycleBXml).document;
    return std::nullopt;
  };
  const OxmlContract contract = InspectOxmlContract(parsed.document, {}, resolveUse);

  auto findField = [&](const std::string& p) -> const ContractField* {
    for (const auto& f : contract.fields) {
      if (f.path == p) return &f;
    }
    return nullptr;
  };

  CheckEq(contract.params.size(), std::size_t{2}, "root contract captures 2 <Param> declarations");
  Check(findField("heading") == nullptr, "root <Param> heading excluded from context fields");
  const auto* tf = findField("toggle_flag");
  Check(tf != nullptr && tf->isTwoWay && tf->inferredType == ContractFieldType::Boolean,
        "bind-value override promotes <Param> name into two-way context Boolean field");

  const auto* hiddenF = findField("is_hidden");
  Check(hiddenF != nullptr && hiddenF->conditionalOnly && hiddenF->inferredType == ContractFieldType::Boolean,
        "C-style !is_hidden inferred as conditionalOnly Boolean");
  const auto* scoreF = findField("score");
  Check(scoreF != nullptr && scoreF->inferredType == ContractFieldType::Number, "score >= 10 inferred as Number");
  const auto* tagsF = findField("tags");
  Check(tagsF != nullptr && tagsF->inferredType == ContractFieldType::Array, "#tags inferred as Array");

  const auto* curF = findField("cur_val");
  const auto* maxF = findField("max_val");
  const auto* pctF = findField("standalone_pct");
  Check(curF != nullptr && curF->sampleHint == "divided_num", "numerator gets divided_num hint");
  Check(maxF != nullptr && maxF->sampleHint == "divided_den", "denominator gets divided_den hint");
  Check(pctF != nullptr && pctF->sampleHint == "progress", "ProgressBar value gets progress hint");

  const auto* sldF = findField("speed_val");
  Check(sldF != nullptr && sldF->hasSliderRange && sldF->minVal == 10.0f && sldF->maxVal == 50.0f && sldF->step == 5.0f,
        "Slider extracts min/max/step range");
  const auto* modeF = findField("mode_opt");
  Check(modeF != nullptr && modeF->radioOptions.size() == 2 && modeF->radioOptions[0] == "solo" &&
            modeF->radioOptions[1] == "coop",
        "RadioGroup collects nested RadioButton option values");
  const auto* colF = findField("accent_hex");
  const auto* sprF = findField("badge_tex");
  Check(colF != nullptr && colF->sampleHint == "color", "inline style color binding gets color hint");
  Check(sprF != nullptr && sprF->sampleHint == "sprite", "sprite attr gets sprite hint");

  Check(findField("rows") != nullptr && findField("rows")->inferredType == ContractFieldType::Array,
        "repeater list rows inferred as Array");
  Check(findField("rows[].title") != nullptr, "same-node attr extracts rows[].title");
  Check(findField("rows[].locked") != nullptr && findField("rows[].locked")->conditionalOnly,
        "same-node visible extracts conditionalOnly rows[].locked");
  Check(findField("rows[].cells[].label") != nullptr, "nested repeater extracts rows[].cells[].label");
  Check(findField("entry") == nullptr && findField("idx") == nullptr, "repeater locals do not leak to context");

  Check(findField("card_heading") != nullptr, "<Card> call-site attr extracted in caller scope");
  Check(findField("card_disabled") != nullptr && findField("card_disabled")->conditionalOnly,
        "<Card> call-site disabled attr extracted in caller scope");
  Check(findField("disabled") != nullptr, "<Use> template context field 'disabled' not masked by call-site attr");
  Check(findField("title") == nullptr, "<Use> <Param name='title'> does not leak into root context");
  Check(findField("shared_ctx_val") != nullptr, "<Use> template non-param context variable extracted");
  Check(findField("slot_body_text") != nullptr, "caller <Slot name='body'> projected binding extracted");
  Check(findField("unused_fallback") == nullptr, "overridden <Slot> fallback is not extracted");
  Check(findField("used_fallback") != nullptr, "unmatched <Slot> fallback binding extracted");
  CheckEq(contract.slots.size(), std::size_t{2}, "2 slots extracted from <Use>");
  CheckEq(contract.refs.size(), std::size_t{1}, "ref extracted");

  CheckEq(contract.callbacks.size(), std::size_t{2}, "on_flag_changed and pick_entry callbacks extracted");
  Check(contract.callbacks[1].name == "pick_entry", "callback argument parens stripped");
  CheckEq(contract.unsupportedAttrs.size(), std::size_t{2}, "on-blur and onclick flagged in unsupportedAttrs");
}

void TestStage12AutoSeedingAndLiveEdits() {
  std::cout << "[Stage 1.2: AutoSeeded defaults, live mutation, array resize, & sidecar auto-discovery]\n";
  TempDirGuard tmp("oct_ui_s12_auto");
  WriteTinyPngTexture(tmp.dir / "assets/images/ui_badge.png", 40, 180, 220, 255);
  WriteTempTextFile(tmp.dir / "assets/ui/status_card.oxml", R"(
    <OXML>
      <Param name="hdr" default="Overview" />
      <Canvas width="640" height="480">
        <Column width="400" padding="12" gap="6">
          <Label ref="hdr_lbl" text="{hdr}" height="24" />
          <Label ref="ratio_lbl" text="{cur_pts / max_pts}" height="24" />
          <Image ref="ico_img" sprite="{icon_id}" width="24" height="24" />
          <ProgressBar ref="pbar" value="{pct}" color="{bar_hex}" width="200" height="16" />
          <Slider ref="sld" min="10" max="30" step="5" bind-value="spd" width="200" height="20" />
          <RadioGroup bind-value="diff">
            <RadioButton value="easy" text="Easy" width="80" height="24" />
            <RadioButton value="hard" text="Hard" width="80" height="24" />
          </RadioGroup>
          <Column ref="list_col" width="220" height="auto">
            <Label each="r in rows" text="{r.name}" height="20" />
          </Column>
        </Column>
      </Canvas>
    </OXML>
  )");

  sol::state lua;
  Registry reg;
  TestUiBindingContext bindCtx(&reg);
  SetupUiTestRegistry(reg, lua, bindCtx, tmp.dir);
  auto& previewer = reg.Get<UIPreviewer>();

  Check(previewer.MountPreview("status_card.oxml"), "mounts status_card.oxml with zero explicit mock");
  Check(previewer.GetMockSourceMode() == MockSourceMode::AutoSeeded, "defaults to AutoSeeded mode");
  Check(!previewer.IsMockModified(), "fresh AutoSeeded preview starts unmodified");

  const auto seededFields = previewer.CollectMockFields();
  auto findMockField = [&](const std::string& path) -> const MockFieldEntry* {
    const auto it = std::ranges::find_if(seededFields, [&](const MockFieldEntry& f) { return f.path == path; });
    return it != seededFields.end() ? &(*it) : nullptr;
  };
  Check(findMockField("cur_pts") != nullptr && findMockField("cur_pts")->numberValue == 75.0,
        "AutoSeeded divided numerator defaults to 75");
  Check(findMockField("max_pts") != nullptr && findMockField("max_pts")->numberValue == 100.0,
        "AutoSeeded divided denominator defaults to 100");
  Check(findMockField("pct") != nullptr && std::abs(findMockField("pct")->numberValue - 0.65) < 1e-4,
        "AutoSeeded standalone ProgressBar value defaults to 0.65");
  Check(findMockField("spd") != nullptr && findMockField("spd")->numberValue == 20.0,
        "AutoSeeded Slider value defaults to (min + max) * 0.5 = 20");
  Check(findMockField("diff") != nullptr && findMockField("diff")->stringValue == "easy",
        "AutoSeeded RadioGroup defaults to first RadioButton value");
  Check(findMockField("bar_hex") != nullptr && findMockField("bar_hex")->stringValue == "#4A5568",
        "AutoSeeded color hint defaults to #4A5568");
  Check(findMockField("icon_id") != nullptr && findMockField("icon_id")->stringValue == "ui_badge",
        "AutoSeeded sprite hint defaults to first catalog texture");

  const sol::table pinned = lua.registry()["__octarine_preview_pin"];
  Check(pinned.valid(), "mounted view table pinned");
  CheckEq(pinned["refs"]["hdr_lbl"]["get_text"](pinned["refs"]["hdr_lbl"]).get<std::string>(), std::string("Overview"),
          "<Param> hdr initialized to default");
  const Entity listCol = pinned["refs"]["list_col"]["entity"].get<Entity>();
  CheckEq(reg.GetChildren(listCol).size(), std::size_t{3}, "AutoSeeded repeater defaults to 3 items");

  Check(previewer.SetMockParam("hdr", "LiveHeader"), "SetMockParam succeeds");
  CheckEq(pinned["refs"]["hdr_lbl"]["get_text"](pinned["refs"]["hdr_lbl"]).get<std::string>(),
          std::string("LiveHeader"), "SetMockParam updates rendered label");
  Check(previewer.SetMockFieldNumber("pct", 0.25), "SetMockFieldNumber succeeds");
  Check(previewer.IsMockModified(), "live edit sets IsMockModified");
  Check(previewer.ResizeMockArray("rows", 5), "ResizeMockArray expands repeater to 5 items");
  CheckEq(reg.GetChildren(listCol).size(), std::size_t{5}, "repeater updated to 5 children cleanly");
  Check(previewer.ResizeMockArray("rows", 2), "ResizeMockArray shrinks repeater to 2 items");
  CheckEq(reg.GetChildren(listCol).size(), std::size_t{2}, "repeater shrunk to 2 children cleanly");

  Check(previewer.SaveMockSidecar(), "SaveMockSidecar writes status_card.preview.lua");
  Check(!previewer.IsMockModified(), "SaveMockSidecar clears Modified state");
  Check(std::filesystem::exists(tmp.dir / "assets/ui/status_card.preview.lua"),
        "status_card.preview.lua written beside .oxml");

  previewer.UnmountPreview(true);
  Check(previewer.MountPreview("status_card.oxml"), "remounts status_card.oxml cleanly");
  Check(previewer.GetMockSourceMode() == MockSourceMode::SidecarPreview, "auto-discovers status_card.preview.lua");
  Check(previewer.ResetToAutoSeeded(), "ResetToAutoSeeded switches back to AutoSeeded mode");
  Check(previewer.GetMockSourceMode() == MockSourceMode::AutoSeeded, "ResetToAutoSeeded active");
  previewer.UnmountPreview(true);
}

void TestStage12HotReloadPresetsAndErrorRecovery() {
  std::cout << "[Stage 1.2: Hot-reload tweak preservation, presets schema, sandbox, & error recovery]\n";
  TempDirGuard tmp("oct_ui_s12_reload");
  const auto viewPath = tmp.dir / "assets/ui/card_reload.oxml";
  const auto sidecarPath = tmp.dir / "assets/ui/card_reload.preview.lua";
  WriteTempTextFile(viewPath, R"(
    <OXML>
      <Param name="hdr" default="Overview" />
      <Canvas width="640" height="480">
        <Column width="400" padding="12">
          <Label ref="hdr_lbl" text="{hdr}" height="24" />
          <ProgressBar ref="pbar" value="{pct}" width="200" height="16" />
        </Column>
      </Canvas>
    </OXML>
  )");

  sol::state lua;
  Registry reg;
  TestUiBindingContext bindCtx(&reg);
  SetupUiTestRegistry(reg, lua, bindCtx, tmp.dir);
  auto& previewer = reg.Get<UIPreviewer>();
  auto& uiRuntime = reg.Get<UIRuntime>();

  Check(previewer.MountPreview("card_reload.oxml"), "mounts clean in AutoSeeded mode");
  Check(previewer.SetMockParam("hdr", "TweakedBeforeReload"), "tweak param before OXML reload");
  Check(previewer.SetMockFieldNumber("pct", 0.9), "tweak pct before OXML reload");
  WriteTempTextFile(viewPath, R"(
    <OXML>
      <Param name="hdr" default="Overview" />
      <Canvas width="640" height="480">
        <Column width="400" padding="12">
          <Label ref="hdr_lbl" text="{hdr}" height="24" />
          <Label ref="added_lbl" text="{added_field}" height="24" />
          <ProgressBar ref="pbar" value="{pct}" width="200" height="16" />
        </Column>
      </Canvas>
    </OXML>
  )");
  BumpFileMtimeSeconds(viewPath, 2);
  uiRuntime.PollHotReload(1.0f, 0.0f);
  previewer.PollMockHotReload(1.0f, 0.0f);
  const sol::table reloadedPin = lua.registry()["__octarine_preview_pin"];
  CheckEq(reloadedPin["refs"]["hdr_lbl"]["get_text"](reloadedPin["refs"]["hdr_lbl"]).get<std::string>(),
          std::string("TweakedBeforeReload"), "OXML hot-reload preserved tweaked param");
  CheckEq(reloadedPin["refs"]["added_lbl"]["get_text"](reloadedPin["refs"]["added_lbl"]).get<std::string>(),
          std::string("Added Field"), "OXML hot-reload auto-seeded newly added field");

  WriteTempTextFile(sidecarPath, R"(
    return {
      default_preset = "wide",
      controller = { on_root_action = function(self, view) view:get_context().added_field = "RootCtrlUpdated" end },
      presets = {
        default = { context = { added_field = "DefaultVal", pct = 0.2 } },
        wide = { params = { hdr = "WideHdr" }, context = { added_field = "WideVal", pct = 0.8 } },
      },
    }
  )");
  Check(previewer.LoadMockScript(sidecarPath.string()), "LoadMockScript loads multi-preset .preview.lua");
  CheckEq(lua.registry()["__octarine_preview_pin"]["refs"]["added_lbl"]["get_text"](
                 lua.registry()["__octarine_preview_pin"]["refs"]["added_lbl"])
              .get<std::string>(),
          std::string("WideVal"), "Stage 1.3 default_preset='wide' selected");
  Check(previewer.TriggerMockCallback("on_root_action"), "Stage 1.3 root-level controller invoked");
  CheckEq(lua.registry()["__octarine_preview_pin"]["refs"]["added_lbl"]["get_text"](
                 lua.registry()["__octarine_preview_pin"]["refs"]["added_lbl"])
              .get<std::string>(),
          std::string("RootCtrlUpdated"), "Stage 1.3 root-level controller updated mounted view");
  Check(previewer.SetMockFieldString("added_field", "WideSaved"), "edit field inside active preset");
  Check(previewer.SaveMockSidecar(), "SaveMockSidecar saves while preserving sibling presets");
  {
    const auto savedTbl = lua.script_file(sidecarPath.string()).get<sol::table>();
    CheckEq(savedTbl["presets"]["default"]["context"]["added_field"].get<std::string>(), std::string("DefaultVal"),
            "SaveMockSidecar preserved sibling 'default' preset");
    CheckEq(savedTbl["presets"]["wide"]["context"]["added_field"].get<std::string>(), std::string("WideSaved"),
            "SaveMockSidecar updated active 'wide' preset");
  }

  WriteTempTextFile(sidecarPath, R"(return 123)");
  BumpFileMtimeSeconds(sidecarPath, 4);
  const Entity preservedRoot = previewer.ActiveRootEntity();
  previewer.PollMockHotReload(1.0f, 0.0f);
  Check(!previewer.LastMockError().empty(), "non-table mock hot-reload sets LastMockError");
  Check(previewer.IsActive() && previewer.ActiveRootEntity().id == preservedRoot.id,
        "broken mock script preserves mounted UI entity tree");

  WriteTempTextFile(sidecarPath,
                    R"(sandbox_escape = 999; return { context = { added_field = "Recovered", pct = 0.5 } })");
  BumpFileMtimeSeconds(sidecarPath, 6);
  previewer.PollMockHotReload(1.0f, 0.0f);
  Check(previewer.LastMockError().empty(), "fixed mock hot-reload clears LastMockError");
  Check(lua["sandbox_escape"] == sol::lua_nil, "mock script sandbox prevents polluting _G");
  CheckEq(lua.registry()["__octarine_preview_pin"]["refs"]["added_lbl"]["get_text"](
                 lua.registry()["__octarine_preview_pin"]["refs"]["added_lbl"])
              .get<std::string>(),
          std::string("Recovered"), "recovered mock script updates rendered label");
  previewer.UnmountPreview(true);
}

void TestStage12NestedRepeatersDisabledAndIconHints() {
  std::cout << "[Stage 1.2: Nested repeaters, disabled=false seed, icon hint, & static contract JSON]\n";
  TempDirGuard tmp("oct_ui_s12_nested");
  WriteTinyPngTexture(tmp.dir / "assets/images/coin.png", 250, 200, 40, 255);
  WriteTempTextFile(tmp.dir / "assets/ui/grid_view.oxml", R"(
    <OXML>
      <Canvas width="640" height="480">
        <Column width="400" padding="10">
          <Button ref="act_btn" disabled="{is_locked}" text="Act" width="100" height="30" />
          <Image ref="ico" icon="{icon_tex}" width="24" height="24" />
          <Column ref="rows_box" each="r in rows" width="300" height="auto">
            <Label each="c in r.cells" text="{c.label}" height="20" />
          </Column>
        </Column>
      </Canvas>
    </OXML>
  )");

  sol::state lua;
  Registry reg;
  TestUiBindingContext bindCtx(&reg);
  SetupUiTestRegistry(reg, lua, bindCtx, tmp.dir);
  auto& previewer = reg.Get<UIPreviewer>();

  // Verify static unmounted contract inspection works without mounting.
  const auto staticRes = lua.safe_script(R"(
    local c = dev.inspect_ui_contract("grid_view.oxml")
    assert(c.active == false and #c.vars > 0, "static inspect_ui_contract returns unmounted contract")
    local j = dev.inspect_ui_contract_json("grid_view.oxml")
    assert(j:find('"rows%[%].cells%[%].label"') ~= nil, "inspect_ui_contract_json includes nested repeater path")
  )",
                                         sol::script_pass_on_error);
  Check(staticRes.valid(), "static dev.inspect_ui_contract[_json] works without mounting");

  Check(previewer.MountPreview("grid_view.oxml"), "mounts nested repeater view in AutoSeeded mode");
  const sol::table pin = lua.registry()["__octarine_preview_pin"];
  const Entity actBtn = pin["refs"]["act_btn"]["entity"].get<Entity>();
  Check(!reg.GetComponent<UIFocusComponent>(actBtn).isDisabled,
        "disabled='{is_locked}' auto-seeds false so button stays active");

  const auto fields = previewer.CollectMockFields();
  bool hasNestedCell = false;
  bool hasCoinIcon = false;
  for (const auto& f : fields) {
    if (f.path == "rows[1].cells[1].label" && !f.isUnset) hasNestedCell = true;
    if (f.path == "icon_tex" && f.stringValue == "coin") hasCoinIcon = true;
  }
  Check(hasNestedCell, "AutoSeeded populates nested repeater rows[1].cells[1].label cleanly");
  Check(hasCoinIcon, "icon='{icon_tex}' auto-seeds first catalog texture");

  // Full nested repeater explicit mock must produce ZERO false unresolved_contract warnings.
  const auto noWarnRes = lua.safe_script(R"(
    assert(dev.preview_ui("grid_view.oxml", {
      context = {
        icon_tex = "coin",
        rows = { { cells = { { label = "A1" }, { label = "A2" } } } }
      }
    }) == true)
    assert(dev.set_ui_param("nonexistent", nil) == false, "set_ui_param rejects nil values")
  )",
                                         sol::script_pass_on_error);
  Check(noWarnRes.valid(), "nested repeater explicit mock mounted and nil param rejected");
  const auto issuesClean = previewer.AuditLayout();
  const bool anyFalseUnresolved =
      std::ranges::any_of(issuesClean, [](const UILayoutIssue& it) { return it.code == "unresolved_contract"; });
  Check(!anyFalseUnresolved, "populated nested repeater triggers zero false unresolved_contract warnings");

  // Missing nested cell label MUST warn and report unset = true in contract vars JSON!
  Check(previewer.SetMockFieldObject("rows[1].cells[1].label", sol::lua_nil), "clears nested cell label");
  const auto issuesMiss = previewer.AuditLayout();
  const bool caughtNested = std::ranges::any_of(issuesMiss, [](const UILayoutIssue& it) {
    return it.code == "unresolved_contract" && it.label == "rows[1].cells[1].label";
  });
  Check(caughtNested, "missing nested cell label emits unresolved_contract");
  const std::string json = previewer.AuditLayoutJson();
  Check(json.find(R"({"path": "rows[].cells[].label")") != std::string::npos &&
            json.find(R"("unset": true)") != std::string::npos,
        "audit_ui_json reports array subfield unset=true accurately");
  previewer.UnmountPreview(true);
}

void TestStage12PartialMocksContractLintAndDevLua() {
  std::cout << "[Stage 1.2: Partial mocks, (unset) rows, unresolved_contract, callback logging, & dev.* Lua API]\n";
  TempDirGuard tmp("oct_ui_s12_lint");
  const auto viewPath = tmp.dir / "assets/ui/lint_view.oxml";
  WriteTempTextFile(viewPath, R"oxml(
    <OXML>
      <Param name="mode_title" default="Panel" />
      <Use name="MiniSlotCard" src="mini_card.oxml" />
      <Canvas width="640" height="480">
        <Column width="400" padding="10">
          <Label ref="ttl" text="{mode_title}: {title}" height="24" />
          <Label ref="sub" text="{subtitle}" height="24" />
          <Label if="{opt_banner}" text="Optional Banner" height="20" />
          <Button ref="save_btn" text="Save" on-click="on_save" on-blur="bad_blur" width="100" height="32" />
          <Button ref="miss_btn" text="Other" on-click="on_missing_handler" width="100" height="32" />
          <MiniSlotCard><Slot name="x" /></MiniSlotCard>
        </Column>
      </Canvas>
    </OXML>
  )oxml");
  WriteTempTextFile(tmp.dir / "assets/ui/mini_card.oxml", R"(
    <OXML><Column width="100" height="30"><Slot name="body"><Label text="CardBody" height="20" /></Slot></Column></OXML>
  )");

  sol::state lua;
  Registry reg;
  TestUiBindingContext bindCtx(&reg);
  SetupUiTestRegistry(reg, lua, bindCtx, tmp.dir);
  auto& previewer = reg.Get<UIPreviewer>();

  // Partial mock: provides title & on_save only; omits subtitle (non-conditional), opt_banner (conditional), and
  // on_missing_handler.
  const auto mountRes = lua.safe_script(R"(
    _G.save_invoked = false
    _G.save_has_view = false
    assert(dev.preview_ui("lint_view.oxml", {
      context = { title = "Main" },
      controller = {
        on_save = function(self, view)
          _G.save_invoked = true
          _G.save_has_view = (type(view) == "table" and view.refs ~= nil)
        end
      }
    }) == true)
  )",
                                        sol::script_pass_on_error);
  Check(mountRes.valid(), "partial explicit mock mounted cleanly via dev.preview_ui");

  const auto issues = previewer.AuditLayout();
  auto hasIssue = [&](const std::string& code, const std::string& labelSub) {
    return std::ranges::any_of(issues, [&](const UILayoutIssue& it) {
      return it.code == code &&
             (it.label.find(labelSub) != std::string::npos || it.message.find(labelSub) != std::string::npos);
    });
  };
  Check(hasIssue("unsupported_attribute", "on-blur"), "AuditLayout emits unsupported_attribute for on-blur");
  Check(hasIssue("unresolved_contract", "subtitle"),
        "AuditLayout emits unresolved_contract for non-conditional subtitle");
  Check(!hasIssue("unresolved_contract", "opt_banner"),
        "AuditLayout does NOT warn unresolved_contract on conditional-only opt_banner");
  Check(hasIssue("unresolved_contract", "on_missing_handler"),
        "AuditLayout warns unresolved_contract on missing explicit controller handler");
  Check(!hasIssue("unresolved_contract", "on_save"), "AuditLayout does NOT warn on implemented on_save handler");

  // Trigger real user callback via OXML on-click & verify view arg forwarding + chronological Event Log!
  lua_getfield(lua.lua_state(), LUA_REGISTRYINDEX, "__octarine_preview_pin");
  const sol::object pinObj(lua.lua_state(), -1);
  lua_pop(lua.lua_state(), 1);
  Check(pinObj.is<sol::table>(), "preview view pinned in Lua registry");
  const Entity saveBtnEnt = pinObj.as<sol::table>()["refs"]["save_btn"]["entity"].get<Entity>();
  Check(reg.HasComponent<UIButtonComponent>(saveBtnEnt), "save_btn has UIButtonComponent");
  reg.GetComponent<UIButtonComponent>(saveBtnEnt).clickFunction();
  Check(lua["save_has_view"].get<bool>(), "wrapped preview controller forwards view arg from OXML on-click");
  Check(previewer.TriggerMockCallback("on_save"), "TriggerMockCallback invokes real controller handler");
  Check(lua["save_invoked"].get<bool>(), "real controller handler on_save executed");
  Check(!previewer.RecentCallbackEvents().empty() &&
            previewer.RecentCallbackEvents().back().find("on_save") != std::string::npos,
        "real controller handler invocation logged chronologically to Event Log");

  // Exercise dev.* mock inspection, seeding, mutating, exporting, and audit_ui_json!
  const auto luaVerify = lua.safe_script(R"(
    local c = dev.inspect_ui_contract()
    assert(c.active == true and #c.params == 1 and c.params[1].name == "mode_title", "inspect_ui_contract params ok")
    local saw_unset = false
    for _, v in ipairs(c.vars) do
      if v.path == "subtitle" and v.unset == true then saw_unset = true end
    end
    assert(saw_unset, "inspect_ui_contract reports subtitle as unset without backfilling")
    assert(dev.seed_ui_mock("subtitle") == true, "dev.seed_ui_mock seeds missing field")
    assert(dev.set_ui_mock_field("subtitle", "Ready") == true, "dev.set_ui_mock_field updates subtitle")
    assert(dev.set_ui_param("mode_title", "Live") == true, "dev.set_ui_param updates mode_title")
    local exported = dev.export_ui_mock_lua()
    assert(exported:find("Ready") ~= nil and exported:find("Live") ~= nil, "dev.export_ui_mock_lua serializes live edits")
    local j = dev.audit_ui_json()
    assert(j:find('"contract"') ~= nil and j:find('"mock_source"') ~= nil and j:find('"mock_modified"') ~= nil,
           "audit_ui_json embeds Stage 1.2 contract & mock metadata")
  )",
                                         sol::script_pass_on_error);
  Check(luaVerify.valid(), "dev.* Stage 1.2 Lua inspection, seeding, mutation, export, and audit_ui_json passed");

  // After seeding subtitle, unresolved_contract for subtitle should disappear!
  const auto postSeedIssues = previewer.AuditLayout();
  const bool stillUnsetSubtitle = std::ranges::any_of(postSeedIssues, [](const UILayoutIssue& it) {
    return it.code == "unresolved_contract" && it.label == "subtitle";
  });
  Check(!stillUnsetSubtitle, "seeding subtitle clears its unresolved_contract warning");
  previewer.UnmountPreview(true);
}

void TestStage13ViewportSimulatorAndFontLegibility() {
  std::cout << "[Stage 1.3: Simulated viewports, font_too_small legibility rule, safe-area flags, & restore]\n";
  SDL_Init(0);
  TTF_Init();
  {
    TempDirGuard tmp("oct_ui_s13_vp");
    WriteTempTextFile(tmp.dir / "config.ini",
                      "Title=VPTest\nStartupScript=main.lua\n"
                      "BaseResolutionWidth=1920\nBaseResolutionHeight=1080\n");
    {
      std::filesystem::create_directories(tmp.dir / "assets/fonts");
      std::ofstream outSmall((tmp.dir / "assets/fonts/tiny.ttf").string(), std::ios::binary);
      outSmall.write(reinterpret_cast<const char*>(kMinimalTestTtf), sizeof(kMinimalTestTtf));
    }
    WriteTempTextFile(tmp.dir / "assets/ui/resp_hud.oxml", R"oxml(
      <Canvas width="0" height="0">
        <Panel id="wide_bar" ref="wide_bar" width="2000" height="80" background="#223344ff">
          <Label id="small_lbl" ref="small_lbl" font="tiny-14" text="{caption}" height="24" />
          <Label id="large_lbl" ref="large_lbl" font="tiny-20" text="{heading}" height="28" />
        </Panel>
      </Canvas>
    )oxml");
    WriteTempTextFile(tmp.dir / "assets/ui/alt_view.oxml", R"oxml(
      <Canvas width="0" height="0"><Label text="Alt" /></Canvas>
    )oxml");

    sol::state lua;
    Registry reg;
    TestUiBindingContext bindCtx(&reg);
    SetupUiTestRegistry(reg, lua, bindCtx, tmp.dir);
    reg.RegisterBulkSystem(UILayoutSystem());
    auto& am = reg.Get<AssetManager>();
    am.AddFontFromMemory("tiny-14", kMinimalTestTtf, sizeof(kMinimalTestTtf), 14.0f);
    am.AddFontFromMemory("tiny-20", kMinimalTestTtf, sizeof(kMinimalTestTtf), 20.0f);
    auto& cfg = reg.Get<GameConfig>();
    cfg.windowWidth = 1920;
    cfg.windowHeight = 1080;

    auto& previewer = reg.Get<UIPreviewer>();
    previewer.SetShowSafeAreaGuides(true);
    previewer.SetIntegerZoomSimulation(true);
    Check(previewer.ShowSafeAreaGuides() && previewer.IntegerZoomSimulation(),
          "safe-area guide & integer zoom simulation toggles stored cleanly");

    Check(previewer.MountPreview("resp_hud.oxml"), "mounts responsive HUD for viewport test");
    previewer.SetSimulatedViewport(1280, 800);
    Check(previewer.HasSimulatedViewport(), "HasSimulatedViewport active at 1280x800");
    CheckEq(cfg.windowWidth, 1280, "SetSimulatedViewport updates GameConfig.windowWidth to 1280");
    CheckEq(cfg.windowHeight, 800, "SetSimulatedViewport updates GameConfig.windowHeight to 800");
    CheckEq(lua["game_window_width"].get<int>(), 1280, "Lua game_window_width synced to 1280");

    reg.Update(0.016f);
    const auto deckIssues = previewer.AuditLayout();
    const bool hasSmallFontWarn = std::ranges::any_of(deckIssues, [](const UILayoutIssue& it) {
      return it.code == "font_too_small" && it.label.find("small_lbl") != std::string::npos;
    });
    const bool falseLargeFontWarn = std::ranges::any_of(deckIssues, [](const UILayoutIssue& it) {
      return it.code == "font_too_small" && it.label.find("large_lbl") != std::string::npos;
    });
    Check(hasSmallFontWarn, "font_too_small warns when 14px font scales to ~9.3px (< 10px) at 1280x800");
    Check(!falseLargeFontWarn, "font_too_small does NOT warn on 20px font (~13.3px >= 10px) at 1280x800");

    // Switching to another view preserves simulated viewport, while narrowing to 800x600 catches overflow.
    Check(previewer.MountPreview("alt_view.oxml"), "switching views preserves simulated viewport");
    Check(previewer.HasSimulatedViewport() && previewer.SimulatedWidth() == 1280,
          "simulated viewport persists across view mount swap");

    Check(previewer.MountPreview("resp_hud.oxml"), "remounts resp_hud.oxml");
    previewer.SetSimulatedViewport(800, 600);
    reg.Update(0.016f);
    const auto compactIssues = previewer.AuditLayout();
    const bool caughtOverflow800 = std::ranges::any_of(compactIssues, [](const UILayoutIssue& it) {
      return it.code == "viewport_overflow" && it.label.find("wide_bar") != std::string::npos;
    });
    Check(caughtOverflow800, "fixed 2000px container triggers viewport_overflow when simulating 800x600");

    const std::string vpJson = previewer.ViewportInfoJson();
    const std::string auditJson = previewer.AuditLayoutJson();
    Check(vpJson.find("\"simulated\": true") != std::string::npos && vpJson.find("800") != std::string::npos,
          "ViewportInfoJson reports active simulated 800x600 viewport");
    Check(auditJson.find("\"simulated\": true") != std::string::npos &&
              auditJson.find("\"ui_scale\"") != std::string::npos,
          "AuditLayoutJson includes Stage 1.3 simulated viewport metadata");

    previewer.UnmountPreview(true);
    Check(!previewer.HasSimulatedViewport(), "UnmountPreview(true) clears simulated viewport");
    CheckEq(cfg.windowWidth, 1920, "UnmountPreview(true) restores original windowWidth (1920)");
    CheckEq(cfg.windowHeight, 1080, "UnmountPreview(true) restores original windowHeight (1080)");
  }
  TTF_Quit();
  SDL_Quit();
}

void TestStage13NamedPresetsStressAndControllerGuard() {
  std::cout << "[Stage 1.3: Named .preview.lua presets, stress synthesis, flat promotion, & controller guard]\n";
  SDL_Init(0);
  TTF_Init();
  {
    TempDirGuard tmp("oct_ui_s13_presets");
    const auto viewPath = tmp.dir / "assets/ui/quest_log.oxml";
    const auto sidecarPath = tmp.dir / "assets/ui/quest_log.preview.lua";
    WriteTempTextFile(viewPath, R"oxml(
      <OXML>
        <Param name="mode" default="full" />
        <Canvas width="640" height="480">
          <Column width="260" padding="8">
            <Label id="title_lbl" ref="title_lbl" text="{mode}: {quest_title}" width="180" height="24" />
            <ProgressBar id="prog_bar" ref="prog_bar" value="{done_count / total_count}" width="180" height="16" />
            <Button id="act_btn" ref="act_btn" text="Claim" on-click="on_claim" width="120" height="28" />
            <Column id="items_col" ref="items_col" width="240" height="auto">
              <Label each="q in quests" text="{q.label}" height="20" />
            </Column>
          </Column>
        </Canvas>
      </OXML>
    )oxml");

    sol::state lua;
    Registry reg;
    TestUiBindingContext bindCtx(&reg);
    SetupUiTestRegistry(reg, lua, bindCtx, tmp.dir);
    reg.RegisterBulkSystem(UILayoutSystem());
    reg.Get<AssetManager>().AddFontFromMemory("default", kMinimalTestTtf, sizeof(kMinimalTestTtf), 16.0f);
    auto& previewer = reg.Get<UIPreviewer>();

    // 1. Stress synthesis with zero sidecar present.
    Check(previewer.MountPreview("quest_log.oxml"), "mounts quest_log in AutoSeeded mode");
    reg.Update(0.016f);
    Check(previewer.ListMockPresets().empty(), "ListMockPresets empty when no presets table exists");

    Check(previewer.ApplyStressPreset("empty"), "ApplyStressPreset('empty') succeeds");
    reg.Update(0.016f);
    CheckEq(previewer.ActiveMockPreset(), std::string("@empty"), "ActiveMockPreset reflects @empty stress state");
    {
      const auto fields = previewer.CollectMockFields();
      bool sawZeroArr = false;
      bool sawEmptyTitle = false;
      double denVal = 0.0;
      for (const auto& f : fields) {
        if (f.path == "quests") sawZeroArr = (f.arrayLength == 0);
        if (f.path == "quest_title") sawEmptyTitle = f.stringValue.empty();
        if (f.path == "total_count") denVal = f.numberValue;
      }
      Check(sawZeroArr && sawEmptyTitle, "@empty sets quests array to 0 items and quest_title to ''");
      Check(denVal > 0.0, "@empty keeps divided_den > 0 to avoid NaN division");
    }

    Check(previewer.SelectMockPreset("@overflow"), "SelectMockPreset('@overflow') synthesizes overflow stress");
    reg.Update(0.016f);
    {
      const auto fields = previewer.CollectMockFields();
      int questLen = 0;
      std::string title;
      for (const auto& f : fields) {
        if (f.path == "quests") questLen = f.arrayLength;
        if (f.path == "quest_title") title = f.stringValue;
      }
      Check(questLen >= 10 && title.size() >= 30, "@overflow populates 10 repeater items and long localization string");
    }
    const auto overflowIssues = previewer.AuditLayout();
    Check(std::ranges::any_of(overflowIssues, [](const UILayoutIssue& it) { return it.code == "text_overflow"; }),
          "@overflow triggers deterministic text_overflow on narrow fixed container");

    // 2. Flat-to-presets promotion & preset CRUD on disk.
    WriteTempTextFile(sidecarPath, R"(
      return {
        params = { mode = "flat" },
        context = { quest_title = "FlatOrig", done_count = 2, total_count = 5, quests = { { label = "Step 1" } } },
        controller = {
          on_claim = function(self, view) end
        }
      }
    )");
    Check(previewer.LoadMockScript(sidecarPath.string()), "loads flat .preview.lua with controller");
    Check(previewer.HasLiveControllerScript(), "HasLiveControllerScript detects function handlers in controller");

    Check(previewer.SetMockFieldString("quest_title", "CompactState"), "edits live field prior to SaveMockPreset");
    Check(previewer.SaveMockPreset("compact", /*setAsDefault=*/true),
          "SaveMockPreset('compact', true) promotes flat .preview.lua to multi-preset table");
    Check(previewer.HasLiveControllerScript(), "preserved controller keeps HasLiveControllerScript = true");
    {
      const auto doc = lua.script_file(sidecarPath.string()).get<sol::table>();
      CheckEq(doc["default_preset"].get<std::string>(), std::string("compact"), "default_preset updated to compact");
      CheckEq(doc["presets"]["default"]["context"]["quest_title"].get<std::string>(), std::string("FlatOrig"),
              "flat promotion preserved original flat mock under presets.default");
      CheckEq(doc["presets"]["compact"]["context"]["quest_title"].get<std::string>(), std::string("CompactState"),
              "SaveMockPreset wrote edited state under presets.compact");
      Check(doc["controller"].is<sol::table>() && doc["controller"]["on_claim"].is<sol::protected_function>(),
            "flat promotion preserved controller.on_claim handler");
    }

    const auto presetList = previewer.ListMockPresets();
    CheckEq(presetList.size(), std::size_t{2}, "ListMockPresets returns 2 authored presets");
    CheckEq(presetList[0], std::string("default"), "ListMockPresets orders 'default' first");

    Check(previewer.SelectMockPreset("default"), "SelectMockPreset('default') switches cleanly");
    CheckEq(previewer.ActiveMockPreset(), std::string("default"), "ActiveMockPreset == 'default'");
    Check(previewer.DeleteMockPreset("default"), "DeleteMockPreset removes non-last preset");
    CheckEq(previewer.ListMockPresets().size(), std::size_t{1}, "only 1 preset remains after delete");
    Check(!previewer.DeleteMockPreset("compact"), "DeleteMockPreset refuses deleting the last remaining preset");
    previewer.UnmountPreview(true);
  }
  TTF_Quit();
  SDL_Quit();
}

void TestStage13BatchMatrixAndDevLua() {
  std::cout << "[Stage 1.3: Batch RunPreviewMatrix, exact PNG pixel sizes, matrix_report.json, & dev.* API]\n";
  SDL_Init(0);
  TTF_Init();
  {
    TempDirGuard tmp("oct_ui_s13_matrix");
    WriteTempTextFile(tmp.dir / "config.ini",
                      "Title=MatrixTest\nStartupScript=main.lua\n"
                      "BaseResolutionWidth=1280\nBaseResolutionHeight=720\n");
    WriteTempTextFile(tmp.dir / "assets/ui/card.oxml", R"oxml(
      <Canvas width="0" height="0">
        <Panel width="280" height="120" background="#283040ff">
          <Label ref="ttl" text="{card_title}" height="24" />
          <Row each="tag in tags" height="20"><Label text="{tag.name}" /></Row>
        </Panel>
      </Canvas>
    )oxml");

    const auto parsedRes = UIPreviewer::ParseResolutionsCsv("1920x1080, 1280x800, bad, 0x100, 800x600");
    CheckEq(parsedRes.size(), std::size_t{3}, "ParseResolutionsCsv accepts 3 valid specs and ignores malformed tokens");

    sol::state lua;
    Registry reg;
    TestUiBindingContext bindCtx(&reg);
    SetupUiTestRegistry(reg, lua, bindCtx, tmp.dir);
    auto& previewer = reg.Get<UIPreviewer>();

    // Wire a software SDL capture callback that writes true lossless WxH PNGs at SimulatedViewport size.
    previewer.SetCaptureCallback([&](const std::string& pngPath) -> bool {
      const auto& cfg = reg.Get<GameConfig>();
      const int w = std::max(1, cfg.windowWidth);
      const int h = std::max(1, cfg.windowHeight);
      SDL_Surface* surf = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
      if (surf == nullptr) return false;
      const auto parent = std::filesystem::path(pngPath).parent_path();
      if (!parent.empty()) std::filesystem::create_directories(parent);
      const bool ok = IMG_SavePNG(surf, pngPath.c_str());
      SDL_DestroySurface(surf);
      return ok;
    });

    Check(previewer.MountPreview("card.oxml"), "mounts card.oxml for matrix & dev.* test");
    const std::string outDir = (tmp.dir / "matrix_out").generic_string();

    const auto luaRes = lua.safe_script(std::string(R"lua(
      assert(dev.set_ui_viewport(1280, 800) == true)
      local vp = dev.get_ui_viewport_json()
      assert(vp:find('"simulated": true') ~= nil and vp:find('1280') ~= nil, "get_ui_viewport_json ok")
      assert(dev.apply_ui_stress_preset("overflow") == true)
      assert(dev.save_ui_preset("heavy", true) == true)
      local pl = dev.list_ui_presets_json()
      assert(pl:find('"heavy"') ~= nil and pl:find('"active_preset": "heavy"') ~= nil, "list_ui_presets_json ok")
      assert(dev.select_ui_preset("heavy") == true)
      local rpt = dev.run_ui_matrix_json(")lua") +
                                            outDir + R"lua(", "1920x1080,800x600", "heavy,@empty")
      assert(rpt:find('"cell_count": 4') ~= nil, "run_ui_matrix_json reports 4 cells (2 presets x 2 res)")
      assert(rpt:find('"html_report_path"') ~= nil and rpt:find('index.html') ~= nil,
             "matrix_report.json includes html_report_path")
      -- Original viewport 1280x800 must be restored after matrix run!
      local vpAfter = dev.get_ui_viewport_json()
      assert(vpAfter:find('"simulated": true') ~= nil and vpAfter:find('1280') ~= nil, "matrix restores prior viewport")
      assert(dev.set_ui_viewport(0, 0) == true)
      assert(dev.get_ui_viewport_json():find('"simulated": false') ~= nil, "set_ui_viewport(0,0) resets to native")
      local badRes = dev.run_ui_matrix_json(")lua" +
                                            outDir + R"lua(", "bogus", "heavy")
      assert(badRes:find('"error"') ~= nil and badRes:find('"cell_count": 0') ~= nil, "bad resolution CSV returns error JSON")
      local missRpt = dev.run_ui_matrix_json(")lua" +
                                            outDir + R"lua(", "640x360", "nonexistent_preset")
      assert(missRpt:find('"missing_preset"') ~= nil and missRpt:find('"capture_ok": false') ~= nil, "missing preset reports missing_preset")
      -- Multi-preset sidecar currently viewing @empty must remain cleanly on @empty (and restore inline Lua mock preset "").
      assert(dev.apply_ui_stress_preset("empty") == true)
      dev.run_ui_matrix_json(")lua" + outDir +
                                            R"lua(", "640x360", "heavy")
      assert(dev.list_ui_presets_json():find('"active_preset": "@empty"') ~= nil, "@empty snapshot stays @empty after matrix")
      assert(dev.preview_ui("card.oxml", { context = { card_title = "InlineLive" } }) == true)
      dev.run_ui_matrix_json(")lua" + outDir +
                                            R"lua(", "640x360", "@empty")
      assert(dev.list_ui_presets_json():find('"active_preset": ""') ~= nil, "inline ExplicitLua snapshot resets active_preset")
    )lua",
                                        sol::script_pass_on_error);
    if (!luaRes.valid()) {
      const sol::error err = luaRes;
      std::cerr << "Stage 1.3 dev.* error: " << err.what() << "\n";
    }
    Check(luaRes.valid(), "Stage 1.3 dev.* viewport, preset, stress, and run_ui_matrix_json passed");

    const auto heavyFhd = tmp.dir / "matrix_out/heavy_1920x1080.png";
    const auto emptyCompact = tmp.dir / "matrix_out/empty_800x600.png";
    const auto reportPath = tmp.dir / "matrix_out/matrix_report.json";
    const auto htmlPath = tmp.dir / "matrix_out/index.html";
    int w1 = 0;
    int h1 = 0;
    int w2 = 0;
    int h2 = 0;
    Check(std::filesystem::exists(reportPath), "matrix_report.json written on disk");
    Check(std::filesystem::exists(htmlPath), "matrix index.html contact sheet written on disk");
    Check(ReadPngDimensions(heavyFhd, w1, h1) && w1 == 1920 && h1 == 1080,
          "heavy_1920x1080.png has exact 1920x1080 PNG dimensions");
    Check(ReadPngDimensions(emptyCompact, w2, h2) && w2 == 800 && h2 == 600,
          "empty_800x600.png has exact 800x600 PNG dimensions");

    // Verify PreviewMatrixResult::htmlReportPath, relative src links, and HTML escaping cleanly.
    PreviewMatrixOptions htmlOpts{};
    htmlOpts.outDir = (tmp.dir / "matrix_html_check").generic_string();
    htmlOpts.resolutions = {{1280, 720}};
    htmlOpts.presets = {"@empty", "missing_<tag>"};
    const PreviewMatrixResult htmlRes = previewer.RunPreviewMatrix(htmlOpts);
    Check(htmlRes.ok, "RunPreviewMatrix succeeds when writing JSON + HTML contact sheet");
    CheckEq(htmlRes.htmlReportPath, (std::filesystem::path(htmlOpts.outDir) / "index.html").generic_string(),
            "PreviewMatrixResult::htmlReportPath points to index.html");
    std::ifstream htmlIn(htmlRes.htmlReportPath);
    Check(htmlIn.is_open(), "HTML contact sheet readable from disk");
    const std::string htmlBody((std::istreambuf_iterator<char>(htmlIn)), std::istreambuf_iterator<char>());
    Check(htmlBody.find("src=\"empty_1280x720.png\"") != std::string::npos,
          "HTML contact sheet uses portable relative PNG paths");
    Check(htmlBody.find("missing_&lt;tag&gt;") != std::string::npos &&
              htmlBody.find("missing_<tag>") == std::string::npos,
          "HTML contact sheet escapes special characters in preset names and messages");
    previewer.UnmountPreview(true);
  }
  TTF_Quit();
  SDL_Quit();
}

void TestStage13CliFlagsAndHeadlessMatrix() {
  std::cout << "[Stage 1.3: CLI flags (--ui-preset, --ui-matrix, --ui-resolutions, --ui-presets) & headless run]\n";
  Game::UiPreviewCliOptions opts{};
  bool consumed = false;
  bool parseErr = false;

  Check(
      Game::TryConsumeUiPreviewFlag("--ui-preset", "compact", true, opts, consumed, parseErr) && consumed && !parseErr,
      "--ui-preset parsed cleanly");
  CheckEq(opts.preset, std::string("compact"), "opts.preset stored");
  Check(
      Game::TryConsumeUiPreviewFlag("--ui-matrix", "out_dir", true, opts, consumed, parseErr) && consumed && !parseErr,
      "--ui-matrix parsed cleanly");
  Check(Game::TryConsumeUiPreviewFlag("--ui-resolutions", "1280x800,800x600", true, opts, consumed, parseErr) &&
            consumed && !parseErr,
        "--ui-resolutions parsed cleanly");
  Check(Game::TryConsumeUiPreviewFlag("--ui-presets", "all", true, opts, consumed, parseErr) && consumed && !parseErr,
        "--ui-presets parsed cleanly");
  Check(opts.HasAnyTrigger(), "HasAnyTrigger true with Stage 1.3 flags");

  TempDirGuard tmp("oct_ui_s13_cli_matrix");
  WriteTempTextFile(tmp.dir / "config.ini",
                    "Title=MatrixCLI\nStartupScript=scripts/main.lua\n"
                    "BaseResolutionWidth=640\nBaseResolutionHeight=360\n"
                    "DefaultWindowWidth=640\nDefaultWindowHeight=360\n");
  WriteTempTextFile(tmp.dir / "scripts/main.lua", R"(error("main.lua must not run in -m ui-preview"))");
  WriteTempTextFile(tmp.dir / "assets/ui/panel.oxml", R"(
    <Canvas width="0" height="0">
      <Panel width="220" height="90" background="#2b303bff">
        <Label text="{banner}" height="24" />
      </Panel>
    </Canvas>
  )");

  Game::UiPreviewCliOptions runOpts{};
  runOpts.file = "panel.oxml";
  runOpts.matrixOutDir = (tmp.dir / "cli_matrix").string();
  runOpts.resolutionsCsv = "640x360,800x600";
  runOpts.presetsCsv = "auto";

  auto game = std::make_unique<Game>();
  game->SetHeadless(true);
  game->SetStartupMode("ui-preview");
  game->SetUiPreviewOptions(runOpts);
  Check(game->Initialize(tmp.dir.string()), "headless Game initializes with --ui-matrix options");
  for (int f = 0; f < 4; ++f) {
    game->StepTicks(1);
  }
  const auto pDefault = tmp.dir / "cli_matrix/default_640x360.png";
  const auto pEmpty = tmp.dir / "cli_matrix/empty_800x600.png";
  const auto pOverflow = tmp.dir / "cli_matrix/overflow_800x600.png";
  const auto pReport = tmp.dir / "cli_matrix/matrix_report.json";
  int wA = 0;
  int hA = 0;
  int wB = 0;
  int hB = 0;
  Check(std::filesystem::exists(pReport), "headless --ui-matrix wrote matrix_report.json");
  Check(ReadPngDimensions(pDefault, wA, hA) && wA == 640 && hA == 360,
        "headless --ui-matrix wrote pixel-exact 640x360 default PNG");
  Check(ReadPngDimensions(pEmpty, wB, hB) && wB == 800 && hB == 600,
        "headless --ui-matrix wrote pixel-exact 800x600 empty PNG");
  Check(std::filesystem::exists(pOverflow) && HasPngMagicHeader(pOverflow),
        "headless --ui-matrix wrote overflow PNG via 'auto' presets");
  game->Destroy();

  // Verify --ui-audit-json - writes JSON to stdout and does NOT create a literal '-' file on disk.
  std::filesystem::remove("-");
  Game::UiPreviewCliOptions stdoutOpts{};
  stdoutOpts.file = "panel.oxml";
  stdoutOpts.auditJsonPath = "-";
  auto gameStdout = std::make_unique<Game>();
  gameStdout->SetHeadless(true);
  gameStdout->SetStartupMode("ui-preview");
  gameStdout->SetUiPreviewOptions(stdoutOpts);
  Check(gameStdout->Initialize(tmp.dir.string()), "headless Game initializes for --ui-audit-json -");
  {
    std::ostringstream cap;
    std::streambuf* prevBuf = std::cout.rdbuf(cap.rdbuf());
    for (int f = 0; f < 3; ++f) {
      gameStdout->StepTicks(1);
    }
    std::cout.rdbuf(prevBuf);
    const std::string printed = cap.str();
    Check(printed.find("\"issue_count\"") != std::string::npos && printed.find("panel.oxml") != std::string::npos,
          "--ui-audit-json - writes audit JSON to stdout");
  }
  Check(!std::filesystem::exists("-"), "--ui-audit-json - does not create a literal '-' file");
  std::filesystem::remove("-");
  gameStdout->Destroy();
}

void TestRepeaterPreservesSiblingOrderAcrossRebuilds() {
  std::cout << "[Repeater: preserves declared sibling order across rebuilds]\n";
  sol::state lua;
  Registry reg;
  TestUiBindingContext bindCtx(&reg);
  const TempDirGuard tmp("oct_ui_repeater_order");
  SetupUiTestRegistry(reg, lua, bindCtx, tmp.dir);
  reg.RegisterBulkSystem(UILayoutSystem());

  const auto mountRes = lua.safe_script(R"(
    _G.obs = ui.observable({
      items = { { label = "ItemA" }, { label = "ItemB" } }
    })
    _G.view = ui.mount([[
      <Canvas width="400" height="400">
        <Column ref="col" width="300" height="auto" gap="4">
          <Label ref="hdr" text="Header" height="20" />
          <Label each="item in items" text="{item.label}" height="20" />
          <Button ref="ftr" text="Footer" width="100" height="24" />
        </Column>
      </Canvas>
    ]], { context = _G.obs })
  )",
                                        sol::script_pass_on_error);
  Check(mountRes.valid(), "repeater sibling order view mounted");

  const Entity colEnt = lua["view"]["refs"]["col"]["entity"].get<Entity>();
  const Entity hdrEnt = lua["view"]["refs"]["hdr"]["entity"].get<Entity>();
  const Entity ftrEnt = lua["view"]["refs"]["ftr"]["entity"].get<Entity>();

  auto checkOrder = [&](const char* phase, const size_t expectedItems) {
    reg.Update(1.0f / 60.0f);
    const auto kids = reg.GetChildren(colEnt);
    CheckEq(kids.size(), expectedItems + 2, std::string(phase) + ": total child count matches");
    if (kids.size() == expectedItems + 2) {
      CheckEq(kids.front().id, hdrEnt.id, std::string(phase) + ": header remains first child");
      CheckEq(kids.back().id, ftrEnt.id, std::string(phase) + ": footer remains last child");
      const float hdrTop = reg.GetComponent<UIRectComponent>(hdrEnt).top;
      const float ftrTop = reg.GetComponent<UIRectComponent>(ftrEnt).top;
      Check(ftrTop > hdrTop, std::string(phase) + ": footer lays out below header");
      if (expectedItems > 0) {
        const float lastItemBottom = reg.GetComponent<UIRectComponent>(kids[expectedItems]).bottom;
        Check(ftrTop >= lastItemBottom, std::string(phase) + ": footer lays out below last repeater item");
      }
    }
  };

  checkOrder("initial (2 items)", 2);
  Check(lua.safe_script("_G.obs.items = {}").valid(), "shrink items to 0");
  checkOrder("shrunk (0 items)", 0);
  Check(lua.safe_script("_G.obs.items = { {label='1'}, {label='2'}, {label='3'}, {label='4'} }").valid(),
        "expand items to 4");
  checkOrder("expanded (4 items)", 4);
}

void TestPreviewerPreservesControllerOnSidecarAndPresetSaves() {
  std::cout << "[UIPreviewer: preserves controller functions on SaveMockSidecar/SaveMockPreset/DeleteMockPreset]\n";
  TempDirGuard tmp("oct_ui_ctrl_preserve");
  const auto viewPath = tmp.dir / "assets/ui/ctrl_view.oxml";
  const auto sidecarPath = tmp.dir / "assets/ui/ctrl_view.preview.lua";
  WriteTempTextFile(viewPath, R"(
    <OXML>
      <Param name="mode" default="SAFE" />
      <Canvas width="640" height="480">
        <Column width="400" padding="12">
          <Label ref="val_lbl" text="{mode}: {hp}" height="24" />
          <Button ref="heal_btn" text="Heal" on-click="on_heal" width="120" height="32" />
        </Column>
      </Canvas>
    </OXML>
  )");
  WriteTempTextFile(sidecarPath, R"(
    local function clamp_hp(v, maxv)
      return math.min(maxv, v)
    end
    return {
      default_preset = "default",
      controller = {
        on_heal = function(self, view)
          local ctx = view:get_context()
          ctx.hp = clamp_hp((ctx.hp or 0) + 10, 100)
        end,
      },
      presets = {
        default = {
          params = { mode = "SAFE" },
          context = { hp = 50 },
        },
        low = {
          params = { mode = "LOW" },
          context = { hp = 15 },
        },
      },
    }
  )");
  const auto dynSidecar = tmp.dir / "assets/ui/ctrl_dyn.preview.lua";
  const auto dynView = tmp.dir / "assets/ui/ctrl_dyn.oxml";
  WriteTempTextFile(dynView, R"(
    <Canvas width="400" height="300">
      <Button text="Go" on-click="on_go" width="80" height="30" />
    </Canvas>
  )");
  WriteTempTextFile(dynSidecar, R"(
    local function make_mock()
      return { controller = { on_go = function() end }, context = { x = 1 } }
    end
    return make_mock()
  )");

  sol::state lua;
  Registry reg;
  TestUiBindingContext bindCtx(&reg);
  SetupUiTestRegistry(reg, lua, bindCtx, tmp.dir);
  auto& previewer = reg.Get<UIPreviewer>();

  Check(previewer.MountPreview("ctrl_view.oxml"), "mounts ctrl_view.oxml with sidecar");
  Check(previewer.HasLiveControllerScript(), "initial HasLiveControllerScript is true");
  Check(previewer.SetMockFieldNumber("hp", 65), "mutates hp before SaveMockSidecar");
  Check(previewer.SaveMockSidecar(), "SaveMockSidecar succeeds while preserving controller");
  Check(previewer.HasLiveControllerScript(), "HasLiveControllerScript stays true after SaveMockSidecar");
  Check(previewer.TriggerMockCallback("on_heal"), "on_heal callback executes after SaveMockSidecar");
  CheckEq(lua.registry()["__octarine_preview_pin"]["refs"]["val_lbl"]["get_text"](
                 lua.registry()["__octarine_preview_pin"]["refs"]["val_lbl"])
              .get<std::string>(),
          std::string("SAFE: 75"), "preserved controller + preamble helper updated hp to 75");

  Check(previewer.SaveMockPreset("tmp_p", false), "SaveMockPreset succeeds while preserving controller");
  Check(previewer.HasLiveControllerScript(), "HasLiveControllerScript stays true after SaveMockPreset");
  Check(previewer.DeleteMockPreset("tmp_p"), "DeleteMockPreset succeeds while preserving controller");
  Check(previewer.HasLiveControllerScript(), "HasLiveControllerScript stays true after DeleteMockPreset");
  Check(previewer.SelectMockPreset("low"), "re-selecting low preset after saves still works");
  Check(previewer.TriggerMockCallback("on_heal"), "on_heal callback still executes after preset save/delete");
  CheckEq(lua.registry()["__octarine_preview_pin"]["refs"]["val_lbl"]["get_text"](
                 lua.registry()["__octarine_preview_pin"]["refs"]["val_lbl"])
              .get<std::string>(),
          std::string("LOW: 25"), "preserved controller updated low preset hp to 25");

  // Unpreservable dynamic builder script must refuse overwrite unless force=true.
  Check(previewer.MountPreview("ctrl_dyn.oxml"), "mounts dynamic builder mock");
  Check(previewer.HasLiveControllerScript(), "dynamic builder sets HasLiveControllerScript = true");
  Check(!previewer.SaveMockSidecar(), "SaveMockSidecar refuses overwrite without force when unpreservable");
  Check(!previewer.LastMockError().empty(), "refused save populates LastMockError");
  Check(previewer.SaveMockSidecar("", /*force=*/true), "SaveMockSidecar succeeds when force=true");
  Check(!previewer.HasLiveControllerScript(), "forced data-only save clears HasLiveControllerScript");
  previewer.UnmountPreview(true);
}
#endif  // !OCTARINE_SHIPPED

void TestImageSrcAndProgressBarFillColorAliases() {
  std::cout << "[Image src & ProgressBar fill-color attribute aliases]\n";
  sol::state lua;
  Registry reg;
  TestUiBindingContext bindCtx(&reg);
  const TempDirGuard tmp("oct_ui_img_src_fillcolor");
  SetupUiTestRegistry(reg, lua, bindCtx, tmp.dir);
  reg.RegisterBulkSystem(UILayoutSystem());

  const std::string xml = R"(
    <Canvas width="400" height="200">
      <Image ref="img_static" src="logo_tex" width="32" height="32" />
      <Image ref="img_dyn" src="{dyn_icon}" width="32" height="32" />
      <ProgressBar ref="bar" value="0.5" fill-color="#44d060" track-color="#112233" width="120" height="16" />
    </Canvas>
  )";

  const OxmlParseResult parsed = OxmlParser::Parse(xml);
  Check(parsed.ok, "parsed Image src + ProgressBar fill-color test OXML");
  const OxmlAssetRefs refs = OxmlParser::CollectStaticAssetRefs(parsed.document);
  Check(std::ranges::find(refs.spriteIds, std::string("logo_tex")) != refs.spriteIds.end(),
        "CollectStaticAssetRefs captures Image src asset id for bake validation");

#ifndef OCTARINE_SHIPPED
  const OxmlContract contract = InspectOxmlContract(parsed.document);
  bool foundDynSpriteHint = false;
  for (const auto& f : contract.fields) {
    if (f.path == "dyn_icon" && f.sampleHint == "sprite") foundDynSpriteHint = true;
  }
  Check(foundDynSpriteHint, "InspectOxmlContract infers sprite hint from Image src='{dyn_icon}'");
#endif

  lua.safe_script(R"(
    _G.obs = ui.observable({ dyn_icon = "logo_tex" })
    _G.view = ui.mount([[
      <Canvas width="400" height="200">
        <Image ref="img_static" src="logo_tex" width="32" height="32" />
        <Image ref="img_dyn" src="{dyn_icon}" width="32" height="32" />
        <ProgressBar ref="bar" value="0.5" fill-color="#44d060" track-color="#112233" width="120" height="16" />
      </Canvas>
    ]], { context = _G.obs })
  )");

  const auto imgStaticId = lua["view"]["refs"]["img_static"]["entity"].get<Entity>();
  const auto imgDynId = lua["view"]["refs"]["img_dyn"]["entity"].get<Entity>();
  const auto barId = lua["view"]["refs"]["bar"]["entity"].get<Entity>();

  Check(reg.HasComponent<SpriteComponent>(imgStaticId) &&
            reg.GetComponent<SpriteComponent>(imgStaticId).assetId == "logo_tex",
        "<Image src='logo_tex'> attaches SpriteComponent");
  Check(
      reg.HasComponent<SpriteComponent>(imgDynId) && reg.GetComponent<SpriteComponent>(imgDynId).assetId == "logo_tex",
      "<Image src='{dyn_icon}'> attaches bound SpriteComponent");

  lua.safe_script("_G.obs.dyn_icon = 'alt_tex'");
  CheckEq(reg.GetComponent<SpriteComponent>(imgDynId).assetId, std::string("alt_tex"),
          "mutating bound observable updates <Image src='{dyn_icon}'> SpriteComponent");

  Check(reg.HasComponent<SquarePrimitiveComponent>(barId), "<ProgressBar> attaches SquarePrimitiveComponent");
  const auto& sq = reg.GetComponent<SquarePrimitiveComponent>(barId);
  CheckEq(static_cast<int>(sq.color.r), 0x44, "<ProgressBar fill-color> red channel");
  CheckEq(static_cast<int>(sq.color.g), 0xd0, "<ProgressBar fill-color> green channel");
  CheckEq(static_cast<int>(sq.color.b), 0x60, "<ProgressBar fill-color> blue channel");
  CheckEq(static_cast<int>(sq.trackColor.r), 0x11, "<ProgressBar track-color> red channel");
  CheckEq(static_cast<int>(sq.trackColor.g), 0x22, "<ProgressBar track-color> green channel");
  CheckEq(static_cast<int>(sq.trackColor.b), 0x33, "<ProgressBar track-color> blue channel");
}

void TestBatchDUIRuntimeLifecycleExprAndSelectiveRefresh() {
  std::cout << "[batch-d] quote-safe NormalizeLuaExpr, selective observable refresh, 64-bit IDs, UnmountAllViews & "
               "coroutines\n";
  Game game;
  Registry& reg = *game.GetRegistry();
  reg.Set<GameConfig>(GameConfig{});
  reg.RegisterBulkSystem(UILayoutSystem());
  auto eventBus = std::make_unique<EventBus>();
  auto& btnSys = reg.Set<UIButtonSystem>(UIButtonSystem{});
  btnSys.Init(&reg, eventBus);

  sol::state& lua = game.GetLua();
  lua.open_libraries(sol::lib::base, sol::lib::coroutine, sol::lib::math, sol::lib::string, sol::lib::table);
  LuaModuleBinding<UIModule>::install(lua, game);
#ifndef OCTARINE_SHIPPED
  LuaModuleBinding<DevModule>::install(lua, game);
#endif
  auto* uiRuntime = reg.TryGet<UIRuntime>();
  Check(uiRuntime != nullptr, "UIModule installs UIRuntime on Registry");

  // Recycle initial entity slots so mounted UI widgets receive generation > 0 EntityIDs (ENG-ECS-04).
  {
    std::vector<Entity> recycled;
    recycled.reserve(16);
    for (int i = 0; i < 16; ++i) {
      recycled.push_back(reg.CreateEntity());
    }
    for (const Entity e : recycled) {
      reg.BlamEntity(e);
    }
  }

  const auto mountRes = lua.safe_script(R"(
    _G.unmount_hits = 0
    _G.tog_changes = 0
    _G.sld_changes = 0
    _G.hud_vm = ui.observable({
      hp = 20,
      max_hp = 100,
      items = {
        { title = "Alpha" },
        { title = "Beta" }
      }
    })
    _G.leaked_hud_view = ui.mount([[
      <OXML>
        <Use name="StatBadge" src="&lt;OXML&gt;&lt;Param name='val' default='0' /&gt;&lt;Label text='Badge:{val}' /&gt;&lt;/OXML&gt;" />
        <Canvas width="600" height="400">
          <Column width="400" gap="6">
            <Label ref="status_lbl" text="{hp &lt;= 25 &amp;&amp; 'CRITICAL! A &amp;&amp; B != C || D' || 'OK!'}" />
            <Label ref="hp_lbl" text="{hp}/{max_hp}" />
            <StatBadge ref="badge_node" val="{hp}" />
            <Toggle ref="gen_tog" text="Mute" />
            <Slider ref="gen_sld" min="0" max="10" value="2" width="120" height="16" />
            <Column ref="rep_col">
              <Label each="item in {items}" text="{item.title}" />
            </Column>
          </Column>
        </Canvas>
      </OXML>
    ]], {
      context = _G.hud_vm,
      controller = {
        on_unmount = function() _G.unmount_hits = _G.unmount_hits + 1 end
      }
    })
    _G.leaked_hud_view.refs.gen_tog:on("change", function() _G.tog_changes = _G.tog_changes + 1 end)
    _G.leaked_hud_view.refs.gen_sld:on("change", function() _G.sld_changes = _G.sld_changes + 1 end)
  )",
                                        sol::script_pass_on_error);
  Check(mountRes.valid(), "Batch D HUD view mounts cleanly");

  const Entity statusEnt = lua["leaked_hud_view"]["refs"]["status_lbl"]["entity"].get<Entity>();
  const Entity hpEnt = lua["leaked_hud_view"]["refs"]["hp_lbl"]["entity"].get<Entity>();
  const Entity badgeEnt = lua["leaked_hud_view"]["refs"]["badge_node"]["entity"].get<Entity>();
  const Entity togEnt = lua["leaked_hud_view"]["refs"]["gen_tog"]["entity"].get<Entity>();
  const Entity sldEnt = lua["leaked_hud_view"]["refs"]["gen_sld"]["entity"].get<Entity>();
  const Entity repColEnt = lua["leaked_hud_view"]["refs"]["rep_col"]["entity"].get<Entity>();

  Check(togEnt.GetGeneration() > 0 && sldEnt.GetGeneration() > 0, "Toggle and Slider have generation > 0 EntityIDs");
  CheckEq(reg.GetComponent<TextLabelComponent>(statusEnt).text, std::string("CRITICAL! A && B != C || D"),
          "NormalizeLuaExpr preserves !, &&, !=, and || inside quoted string literals");
  CheckEq(reg.GetComponent<TextLabelComponent>(badgeEnt).text, std::string("Badge:20"),
          "<Use> badge renders initial bound prop");

  const auto initialRepKids = reg.GetChildren(repColEnt);
  CheckEq(initialRepKids.size(), static_cast<std::size_t>(2), "Repeater initially spawns 2 items");

  // Scalar writes to vm.hp must update status/hp/badge WITHOUT blamming or respawning repeater items.
  lua.safe_script("_G.hud_vm.hp = 85");
  CheckEq(reg.GetComponent<TextLabelComponent>(statusEnt).text, std::string("OK!"),
          "Status label updates on scalar vm.hp write");
  CheckEq(reg.GetComponent<TextLabelComponent>(hpEnt).text, std::string("85/100"),
          "HP label updates on scalar vm.hp write");
  CheckEq(reg.GetComponent<TextLabelComponent>(badgeEnt).text, std::string("Badge:85"),
          "<Use> badge updates when bound prop key changes");

  const auto afterHpRepKids = reg.GetChildren(repColEnt);
  CheckEq(afterHpRepKids.size(), static_cast<std::size_t>(2), "Repeater still has 2 items after vm.hp write");
  if (initialRepKids.size() == 2 && afterHpRepKids.size() == 2) {
    CheckEq(afterHpRepKids[0].id, initialRepKids[0].id, "Repeater item 0 EntityID preserved across vm.hp write");
    CheckEq(afterHpRepKids[1].id, initialRepKids[1].id, "Repeater item 1 EntityID preserved across vm.hp write");
  }

  // Nested item field mutation updates item label in-place without respawning repeater entities.
  lua.safe_script("_G.hud_vm.items[1].title = 'AlphaPlus'");
  const auto afterItemFieldKids = reg.GetChildren(repColEnt);
  if (afterItemFieldKids.size() == 2 && initialRepKids.size() == 2) {
    CheckEq(afterItemFieldKids[0].id, initialRepKids[0].id, "Item field edit updates in place without entity respawn");
    CheckEq(reg.GetComponent<TextLabelComponent>(afterItemFieldKids[0]).text, std::string("AlphaPlus"),
            "Repeater item label text updated in place");
  }

  // Replacing vm.items rebuilds repeater AND must NOT erase generation > 0 Toggle/Slider callbacks (ENG-ECS-04).
  lua.safe_script("_G.hud_vm.items = { { title = 'One' }, { title = 'Two' }, { title = 'Three' } }");
  CheckEq(reg.GetChildren(repColEnt).size(), static_cast<std::size_t>(3), "Replacing vm.items rebuilds repeater to 3");

  btnSys.TriggerButton(togEnt, reg.GetComponent<UIButtonComponent>(togEnt));
  CheckEq(lua["tog_changes"].get<int>(), 1, "Generation > 0 Toggle on('change') survives ClearRepeaterSpawnedItems");
  lua.safe_script("_G.leaked_hud_view.refs.gen_sld:set_value(7.5)");
  Check(std::abs(lua.script("return _G.leaked_hud_view.refs.gen_sld:get_value()").get<float>() - 7.5F) < 1e-3F,
        "Generation > 0 Slider state survives ClearRepeaterSpawnedItems");

  // ENG-LUA-08: Verify coroutine safety for ui.observable, expression evaluation, and dev.* preview bindings.
  const auto coRes = lua.safe_script(R"(
    local co = coroutine.create(function()
      local local_obs = ui.observable({ v = 10 })
      local_obs.v = 20
      _G.hud_vm.hp = 15
      if dev and dev.audit_ui then
        local a = dev.audit_ui()
        local b = dev.list_ui_views()
        local c = dev.inspect_ui_contract("<Canvas><Label text='{foo}'/></Canvas>")
        assert(type(a) == "table" and type(b) == "table" and type(c) == "table")
      end
      return local_obs.v
    end)
    local ok, val = coroutine.resume(co)
    assert(ok and val == 20, tostring(val))
  )",
                                     sol::script_pass_on_error);
  Check(coRes.valid(), "ui.observable, EvalBindingExpr, and dev.* bindings execute safely inside a Lua coroutine");
  CheckEq(reg.GetComponent<TextLabelComponent>(statusEnt).text, std::string("CRITICAL! A && B != C || D"),
          "Coroutine mutation updated reactive status label");

  // ENG-LUA-05: UnmountAllViews fires on_unmount, clears mounted views, and tolerates retained Lua view tables.
  uiRuntime->UnmountAllViews();
  CheckEq(lua["unmount_hits"].get<int>(), 1, "UIRuntime::UnmountAllViews invokes controller:on_unmount");
  Check(!lua.script("return _G.leaked_hud_view:is_mounted()").get<bool>(),
        "Retained Lua view table reports is_mounted() == false after UnmountAllViews");
  CheckEq(uiRuntime->GetMountedViewsDebugInfo().size(), static_cast<std::size_t>(0),
          "UnmountAllViews clears mounted_views_ list");
  Check(
      lua.safe_script("_G.leaked_hud_view:refresh(); _G.leaked_hud_view:unmount()", sol::script_pass_on_error).valid(),
      "Calling methods on unmounted retained Lua view table is a safe no-op");

  // Mid-refresh unmount + multiple change listeners + Lua error logging in UI callbacks.
  const auto errCountBefore = Logger::RecentScriptErrors().size();
  const uint64_t errSeqBefore = Logger::RecentScriptErrors().empty() ? 0 : Logger::RecentScriptErrors().back().sequence;
  const auto midUnmountRes = lua.safe_script(R"(
    _G.mid_vm = ui.observable({ x = 1 })
    _G.prop_hits = 0
    _G.change_hits = 0
    ui.register_widget("UnmountTriggerWidget", {
      props = { val = "0" },
      template = "<Panel><Label text='{val}'/></Panel>",
      on_prop_changed = function(ctx, k, v)
        _G.prop_hits = _G.prop_hits + 1
        if tostring(v) == "2" and _G.mid_view then
          _G.mid_view:unmount()
          error("ui_prop_boom")
        end
      end
    })
    _G.mid_view = ui.mount([[
      <OXML>
        <Canvas width="400" height="300">
          <Column>
            <UnmountTriggerWidget val="{x}" />
            <Label ref="after_lbl" text="after:{x}" />
            <Button ref="err_btn" text="Go" />
            <Toggle ref="unmount_tog" text="T" />
          </Column>
        </Canvas>
      </OXML>
    ]], { context = _G.mid_vm })
    _G.mid_view.refs.err_btn:on("click", function() error("ui_click_boom") end)
    _G.mid_view.refs.unmount_tog:on("change", function()
      _G.change_hits = _G.change_hits + 1
      _G.mid_view:unmount()
    end)
    _G.mid_view.refs.unmount_tog:on("change", function()
      _G.change_hits = _G.change_hits + 100
    end)
  )",
                                             sol::script_pass_on_error);
  Check(midUnmountRes.valid(), "mid-refresh unmount fixture mounts cleanly");
  const Entity afterLblEnt = lua["mid_view"]["refs"]["after_lbl"]["entity"].get<Entity>();
  const Entity errBtnEnt = lua["mid_view"]["refs"]["err_btn"]["entity"].get<Entity>();
  static_cast<void>(lua["mid_view"]["refs"]["unmount_tog"]["entity"].get<Entity>());

  btnSys.TriggerButton(errBtnEnt, reg.GetComponent<UIButtonComponent>(errBtnEnt));
  const auto errsAfterClick = Logger::RecentScriptErrors();
  const uint64_t errSeqAfterClick = errsAfterClick.empty() ? 0 : errsAfterClick.back().sequence;
  Check(errSeqAfterClick > errSeqBefore || errsAfterClick.size() > errCountBefore,
        "UI ref click callback Lua error is logged via Logger::ErrorLua");

  lua.safe_script("_G.mid_vm.x = 2");
  Check(!reg.IsAlive(afterLblEnt), "mid-refresh unmount destroyed trailing label entity");
  CheckEq(lua["prop_hits"].get<int>(), 1, "on_prop_changed ran once before unmounting mid-refresh");
  const auto errsAfterProp = Logger::RecentScriptErrors();
  const uint64_t errSeqAfterProp = errsAfterProp.empty() ? 0 : errsAfterProp.back().sequence;
  Check(errSeqAfterProp > errSeqAfterClick, "on_prop_changed Lua error is logged via Logger::ErrorLua");

  // Re-mount for toggle change listener unmount test (must not UAF or fire listener #2 after unmount).
  Check(lua.safe_script(R"(
    _G.change_hits = 0
    _G.obs_err = ui.observable({ k = 1 })
    _G.obs_err.__subscribe(_G.obs_err, function() error("ui_obs_boom") end)
    _G.obs_err.k = 2
    _G.tog_view = ui.mount("<Canvas width='200' height='100'><Toggle ref='t' text='T'/></Canvas>")
    _G.tog_view.refs.t:on("change", function()
      _G.change_hits = _G.change_hits + 1
      _G.tog_view:unmount()
    end)
    _G.tog_view.refs.t:on("change", function()
      _G.change_hits = _G.change_hits + 100
    end)
  )",
                        sol::script_pass_on_error)
            .valid(),
        "observable error & toggle unmount fixture setup");
  const auto errsAfterObs = Logger::RecentScriptErrors();
  const uint64_t errSeqAfterObs = errsAfterObs.empty() ? 0 : errsAfterObs.back().sequence;
  Check(errSeqAfterObs > errSeqAfterProp, "observable listener Lua error is logged via Logger::ErrorLua");

  const Entity togUnmountEnt = lua["tog_view"]["refs"]["t"]["entity"].get<Entity>();
  btnSys.TriggerButton(togUnmountEnt, reg.GetComponent<UIButtonComponent>(togUnmountEnt));
  CheckEq(lua["change_hits"].get<int>(), 1, "Toggle change listener stops after first listener unmounts view");
}

void TestDeclarativeOxmlMaterialIdBindings() {
  std::cout << "[ui-materials] OXML/OSS declarative material-id, material, text-material-id, and reactive reset\n";
  sol::state lua;
  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<RenderQueue>(RenderQueue(64));
  registry.RegisterBulkSystem(UILayoutSystem());

  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);
  UIRuntime uiRuntime(&lua, &registry, nullptr);
  sol::table uiTbl = lua.create_table();
  uiRuntime.InstallLuaFunctions(uiTbl);
  lua["ui"] = uiTbl;

  const auto scriptRes = lua.safe_script(R"(
    mat_state = ui.observable({ card_mat = 12, lbl_mat = 19, img_mat = 23 })
    mat_view = ui.mount([[
      <OXML>
        <Canvas width="400" height="300">
          <Panel ref="oss_p" style="background-color: #222233; material-id: 9;" width="60" height="40" />
          <Button ref="btn" text="Go" material-id="{card_mat}" text-material-id="{lbl_mat}" width="80" height="30" />
          <Label ref="lbl" text="Title" material-id="{lbl_mat}" />
          <Image ref="img" sprite="icon_a" material-id="{img_mat}" width="24" height="24" />
        </Canvas>
      </OXML>
    ]], { context = mat_state })
  )",
                                         sol::script_pass_on_error);
  Check(scriptRes.valid() && lua["mat_view"].is<sol::table>(), "declarative material-id mount script succeeded");
  if (!scriptRes.valid() || !lua["mat_view"].is<sol::table>()) return;

  auto getEnt = [&](const char* refName) { return lua["mat_view"]["refs"][refName]["entity"].get<Entity>(); };
  const Entity ossP = getEnt("oss_p");
  const Entity btn = getEnt("btn");
  const Entity lbl = getEnt("lbl");
  const Entity img = getEnt("img");

  CheckEq(registry.GetComponent<SquarePrimitiveComponent>(ossP).materialId, static_cast<uint8_t>(9),
          ".oss material-id applies to Panel SquarePrimitiveComponent");
  CheckEq(registry.GetComponent<SquarePrimitiveComponent>(btn).materialId, static_cast<uint8_t>(12),
          "dynamic material-id applies to Button SquarePrimitiveComponent");
  CheckEq(registry.GetComponent<TextLabelComponent>(btn).materialId, static_cast<uint8_t>(19),
          "dynamic text-material-id applies to Button TextLabelComponent");
  CheckEq(registry.GetComponent<TextLabelComponent>(lbl).materialId, static_cast<uint8_t>(19),
          "dynamic material-id applies to Label TextLabelComponent");
  CheckEq(registry.GetComponent<SpriteComponent>(img).materialId, static_cast<uint8_t>(23),
          "dynamic material-id applies to Image SpriteComponent");

  Check(lua.safe_script("mat_state.card_mat = 0; mat_state.lbl_mat = 300; mat_state.img_mat = nil",
                        sol::script_pass_on_error)
            .valid(),
        "observable material-id update executed");
  CheckEq(registry.GetComponent<SquarePrimitiveComponent>(btn).materialId, static_cast<uint8_t>(0),
          "Button material-id resets cleanly to 0");
  CheckEq(registry.GetComponent<TextLabelComponent>(btn).materialId, static_cast<uint8_t>(255),
          "Button text-material-id clamps >255 to 255");
  CheckEq(registry.GetComponent<SpriteComponent>(img).materialId, static_cast<uint8_t>(0),
          "Image material-id resets cleanly to 0 on nil");
  Check(lua.safe_script("mat_view:unmount()", sol::script_pass_on_error).valid(),
        "declarative material-id view unmounts cleanly");
  registry.ValidateInvariants();
}

#ifndef OCTARINE_SHIPPED
void TestUiPreviewerMinFontPxAndSteamDeckPreset() {
  std::cout << "[UIPreviewer configurable minFontPx and steam_deck 1280x800 preset]\n";
  SDL_Init(0);
  TTF_Init();
  {
    TempDirGuard tmp("oct_ui_min_font_deck");
    WriteTempTextFile(tmp.dir / "config.ini",
                      "Title=DeckAuditTest\nStartupScript=main.lua\n"
                      "BaseResolutionWidth=1280\nBaseResolutionHeight=800\n");
    WriteTempTextFile(tmp.dir / "assets/ui/deck_hud.oxml", R"oxml(
      <Canvas width="0" height="0">
        <Panel width="400" height="120" background="#112233ff">
          <Label id="lbl_10" ref="lbl_10" font="body-10" text="Ten" height="20" />
          <Label id="lbl_11" ref="lbl_11" font="body-11" text="Eleven" height="20" />
          <Label id="lbl_12" ref="lbl_12" font="body-12" text="Twelve" height="20" />
        </Panel>
      </Canvas>
    )oxml");

    sol::state lua;
    Registry reg;
    TestUiBindingContext bindCtx(&reg);
    SetupUiTestRegistry(reg, lua, bindCtx, tmp.dir);
    reg.RegisterBulkSystem(UILayoutSystem());
    auto& am = reg.Get<AssetManager>();
    am.AddFontFromMemory("body-10", kMinimalTestTtf, sizeof(kMinimalTestTtf), 10.0f);
    am.AddFontFromMemory("body-11", kMinimalTestTtf, sizeof(kMinimalTestTtf), 11.0f);
    am.AddFontFromMemory("body-12", kMinimalTestTtf, sizeof(kMinimalTestTtf), 12.0f);

    auto& cfg = reg.Get<GameConfig>();
    cfg.windowWidth = 1280;
    cfg.windowHeight = 800;

    auto& previewer = reg.Get<UIPreviewer>();
    Check(std::abs(previewer.MinFontPx() - 10.0F) < 0.001F, "UIPreviewer default minFontPx is 10.0F");
    Check(previewer.MountPreview("deck_hud.oxml"), "mounts deck_hud.oxml for minFontPx audit");
    reg.Update(0.016f);

    auto hasFontWarn = [](const std::vector<UILayoutIssue>& issues, const char* idToken) {
      return std::ranges::any_of(issues, [&](const UILayoutIssue& it) {
        return it.code == "font_too_small" && it.label.find(idToken) != std::string::npos;
      });
    };

    // Default minFontPx = 10.0F allows 10px, 11px, and 12px.
    const auto defaultIssues = previewer.AuditLayout();
    Check(!hasFontWarn(defaultIssues, "lbl_10"), "minFontPx=10.0F allows 10px text node");
    Check(!hasFontWarn(defaultIssues, "lbl_11"), "minFontPx=10.0F allows 11px text node");
    Check(!hasFontWarn(defaultIssues, "lbl_12"), "minFontPx=10.0F allows 12px text node");

    // Explicit UIAuditConfig with minFontPx = 12.0F flags 10px and 11px, allows 12px.
    const auto strictIssues = previewer.AuditLayout(UIAuditConfig{.minFontPx = 12.0F});
    Check(hasFontWarn(strictIssues, "lbl_10"), "minFontPx=12.0F flags 10px text node as font_too_small");
    Check(hasFontWarn(strictIssues, "lbl_11"), "minFontPx=12.0F flags 11px text node as font_too_small");
    Check(!hasFontWarn(strictIssues, "lbl_12"), "minFontPx=12.0F allows 12px text node");

    // Built-in steam_deck preset sets 1280x800 and minFontPx = 12.0F.
    const auto deckPreset = UIPreviewer::FindViewportPreset("steam_deck");
    Check(deckPreset.has_value(), "FindViewportPreset('steam_deck') resolves built-in preset");
    if (deckPreset.has_value()) {
      CheckEq(deckPreset->width, 1280, "steam_deck preset width is 1280");
      CheckEq(deckPreset->height, 800, "steam_deck preset height is 800");
      Check(std::abs(deckPreset->minFontPx - 12.0F) < 0.001F, "steam_deck preset minFontPx is 12.0F");
    }

    Check(previewer.ApplyViewportPreset("steam_deck"), "ApplyViewportPreset('steam_deck') succeeds");
    CheckEq(previewer.SimulatedWidth(), 1280, "steam_deck preset sets simulated width to 1280");
    CheckEq(previewer.SimulatedHeight(), 800, "steam_deck preset sets simulated height to 800");
    Check(std::abs(previewer.MinFontPx() - 12.0F) < 0.001F, "steam_deck preset sets minFontPx to 12.0F");

    reg.Update(0.016f);
    const auto deckIssues = previewer.AuditLayout();
    Check(hasFontWarn(deckIssues, "lbl_10"), "steam_deck preset audit flags 10px label");
    Check(hasFontWarn(deckIssues, "lbl_11"), "steam_deck preset audit flags 11px label");
    Check(!hasFontWarn(deckIssues, "lbl_12"), "steam_deck preset audit allows 12px label");

    previewer.UnmountPreview(true);
    reg.ValidateInvariants();
  }
  {
    Game::UiPreviewCliOptions cliOpts{};
    bool consumedNext = false;
    bool parseError = false;
    Check(Game::TryConsumeUiPreviewFlag("--ui-min-font-px", "14", true, cliOpts, consumedNext, parseError),
          "--ui-min-font-px flag recognized");
    Check(consumedNext && !parseError && std::abs(cliOpts.minFontPx - 14.0F) < 0.001F,
          "--ui-min-font-px 14 sets minFontPx to 14.0F");

    cliOpts = {};
    Check(Game::TryConsumeUiPreviewFlag("--ui-min-font-px=16.5", "", false, cliOpts, consumedNext, parseError),
          "--ui-min-font-px=16.5 inline flag recognized");
    Check(!consumedNext && !parseError && std::abs(cliOpts.minFontPx - 16.5F) < 0.001F,
          "--ui-min-font-px=16.5 sets minFontPx to 16.5F");

    Check(Game::TryConsumeUiPreviewFlag("--ui-min-font-px", "0", true, cliOpts, consumedNext, parseError) && parseError,
          "--ui-min-font-px 0 reports parseError");
    Check(Game::TryConsumeUiPreviewFlag("--ui-min-font-px=abc", "", false, cliOpts, consumedNext, parseError) &&
              parseError,
          "--ui-min-font-px=abc reports parseError");
    Check(Game::TryConsumeUiPreviewFlag("--ui-min-font-px", "", false, cliOpts, consumedNext, parseError) && parseError,
          "--ui-min-font-px missing arg reports parseError");
  }
  TTF_Quit();
  SDL_Quit();
}
#endif

void TestUiDocumentCacheHitsAndInvalidation() {
  std::cout << "[CPU-09] UIRuntime OXML/OSS document cache hits and selective invalidation\n";
  TempDirGuard tmp("oct_ui_doc_cache_test");
  const auto draftOxml = tmp.dir / "assets/ui/draft.oxml";
  const auto badgeOxml = tmp.dir / "assets/ui/badge.oxml";
  const auto themeOss = tmp.dir / "assets/ui/theme.oss";
  const auto accentOss = tmp.dir / "assets/ui/accent.oss";

  WriteTempTextFile(themeOss, R"(#title_lbl { color: #ff2200; })");
  WriteTempTextFile(accentOss, R"(#accent_lbl { color: #1188ff; })");
  WriteTempTextFile(badgeOxml, R"(<Label ref="badge_lbl" text="BadgeV1" />)");
  WriteTempTextFile(draftOxml, R"(
    <OXML>
      <Style src="theme.oss" />
      <Style src="accent.oss" />
      <Use name="Badge" src="badge.oxml" />
      <Canvas width="800" height="600">
        <Label id="title_lbl" ref="title_lbl" text="DraftV1" />
        <Label id="accent_lbl" ref="accent_lbl" text="Accent" />
        <Badge />
      </Canvas>
    </OXML>
  )");

  sol::state lua;
  Registry reg;
  TestUiBindingContext bindCtx(&reg);
  SetupUiTestRegistry(reg, lua, bindCtx, tmp.dir);
  auto& rt = reg.Get<UIRuntime>();

  // Mount #1: cold miss for draft.oxml + badge.oxml (2 OXML) and theme.oss + accent.oss (2 OSS).
  Check(lua.safe_script(R"(_G.v1 = ui.mount("draft.oxml"); assert(_G.v1 ~= nil))").valid(),
        "initial draft.oxml mount succeeds");
  const Entity title1 = lua["v1"]["refs"]["title_lbl"]["entity"].get<Entity>();
  const Entity badge1 = lua["v1"]["refs"]["badge_lbl"]["entity"].get<Entity>();
  CheckEq(static_cast<int>(reg.GetComponent<TextLabelComponent>(title1).color.r), 0xff,
          "initial theme.oss red channel applied");
  CheckEq(reg.GetComponent<TextLabelComponent>(badge1).text, std::string("BadgeV1"),
          "initial <Use> badge.oxml text applied");

  auto stats = rt.GetDocumentCacheStats();
  CheckEq(stats.oxmlMisses, std::uint64_t{2}, "Mount #1 incurs 2 OXML misses (draft + badge)");
  CheckEq(stats.oxmlHits, std::uint64_t{0}, "Mount #1 incurs 0 OXML hits");
  CheckEq(stats.ossMisses, std::uint64_t{2}, "Mount #1 incurs 2 OSS misses (theme + accent)");
  CheckEq(stats.ossHits, std::uint64_t{0}, "Mount #1 incurs 0 OSS hits");
  CheckEq(stats.oxmlEntryCount, std::size_t{2}, "2 OXML entries cached");
  CheckEq(stats.ossEntryCount, std::size_t{2}, "2 OSS entries cached");

  // Unmount and remount twice: must hit cache for all 4 documents with 0 additional misses.
  Check(lua.safe_script(R"(_G.v1:unmount(); _G.v2 = ui.mount("draft.oxml"); _G.v3 = ui.mount("draft.oxml"))").valid(),
        "repeated draft.oxml mounts succeed");
  stats = rt.GetDocumentCacheStats();
  CheckEq(stats.oxmlMisses, std::uint64_t{2}, "Repeated mounts incur 0 new OXML misses");
  CheckEq(stats.oxmlHits, std::uint64_t{4}, "Repeated mounts record 4 OXML hits (2 per mount)");
  CheckEq(stats.ossMisses, std::uint64_t{2}, "Repeated mounts incur 0 new OSS misses");
  CheckEq(stats.ossHits, std::uint64_t{4}, "Repeated mounts record 4 OSS hits (2 per mount)");

  // Inline OXML + inline OSS caching.
  Check(lua.safe_script(R"(
    local xml = "<Canvas width='200' height='100'><Label id='il' text='Inline' /></Canvas>"
    local css = "#il { color: #123456; }"
    local a = ui.mount(xml, { styles = { css } })
    local b = ui.mount(xml, { styles = { css } })
    a:unmount()
    b:unmount()
  )")
            .valid(),
        "repeated inline OXML + OSS mounts succeed");
  const auto afterInline = rt.GetDocumentCacheStats();
  CheckEq(afterInline.oxmlHits, std::uint64_t{5}, "2nd inline OXML mount hits inline parse cache");
  CheckEq(afterInline.ossHits, std::uint64_t{5}, "2nd inline OSS mount hits inline parse cache");

  // Modify ONLY imported theme.oss: theme.oss invalidates, while draft.oxml, badge.oxml, and accent.oss hit cache.
  WriteTempTextFile(themeOss, R"(#title_lbl { color: #00cc44; })");
  BumpFileMtimeSeconds(themeOss, 2);
  Check(lua.safe_script(R"(_G.v2:unmount(); _G.v3:unmount(); _G.v4 = ui.mount("draft.oxml"))").valid(),
        "mount after theme.oss edit succeeds");
  const Entity title4 = lua["v4"]["refs"]["title_lbl"]["entity"].get<Entity>();
  CheckEq(static_cast<int>(reg.GetComponent<TextLabelComponent>(title4).color.g), 0xcc,
          "modified imported theme.oss updates merged stylesheet color");
  const auto afterCssEdit = rt.GetDocumentCacheStats();
  CheckEq(afterCssEdit.oxmlMisses, afterInline.oxmlMisses, "editing theme.oss causes 0 OXML cache misses");
  CheckEq(afterCssEdit.oxmlHits, afterInline.oxmlHits + 2, "editing theme.oss keeps draft + badge OXML hits");
  CheckEq(afterCssEdit.ossMisses, afterInline.ossMisses + 1, "editing theme.oss causes exactly 1 OSS miss");
  CheckEq(afterCssEdit.ossHits, afterInline.ossHits + 1, "unchanged accent.oss stays an OSS cache hit");

  // Explicit ReloadMountedView must bypass (mtime, fileSize) cache and pick up same-size edits with identical mtime.
  {
    std::error_code mtEc;
    const auto origCssMtime = std::filesystem::last_write_time(themeOss, mtEc);
    const auto origOxmlMtime = std::filesystem::last_write_time(draftOxml, mtEc);
    // Same byte length as "#title_lbl { color: #00cc44; }" and "DraftV1" -> "DraftV2".
    WriteTempTextFile(themeOss, R"(#title_lbl { color: #4422ee; })");
    WriteTempTextFile(draftOxml, R"(
    <OXML>
      <Style src="theme.oss" />
      <Style src="accent.oss" />
      <Use name="Badge" src="badge.oxml" />
      <Canvas width="800" height="600">
        <Label id="title_lbl" ref="title_lbl" text="DraftV2" />
        <Label id="accent_lbl" ref="accent_lbl" text="Accent" />
        <Badge />
      </Canvas>
    </OXML>
  )");
    std::filesystem::last_write_time(themeOss, origCssMtime, mtEc);
    std::filesystem::last_write_time(draftOxml, origOxmlMtime, mtEc);

    const auto views = rt.GetMountedViewsDebugInfo();
    Check(!views.empty(), "mounted view registered before manual ReloadMountedView");
    if (!views.empty()) {
      Check(rt.ReloadMountedView(views.back().id), "explicit ReloadMountedView succeeds on same-size same-mtime edit");
      const Entity reloadedTitle = lua["v4"]["refs"]["title_lbl"]["entity"].get<Entity>();
      CheckEq(reg.GetComponent<TextLabelComponent>(reloadedTitle).text, std::string("DraftV2"),
              "ReloadMountedView picks up same-size same-mtime OXML edit");
      CheckEq(static_cast<int>(reg.GetComponent<TextLabelComponent>(reloadedTitle).color.b), 0xee,
              "ReloadMountedView picks up same-size same-mtime OSS edit");
    }
  }

  // Public ResolveMergedStylesheet must never return null pointers for a single default/failed part.
  {
    const std::vector<UIRuntime::CachedOssLoadResult> singleNullPart(1);
    const auto [sheet, assets] = rt.ResolveMergedStylesheet(singleNullPart);
    Check(sheet != nullptr, "ResolveMergedStylesheet returns non-null stylesheet for single null part");
    Check(assets != nullptr, "ResolveMergedStylesheet returns non-null asset list for single null part");
  }

  Check(lua.safe_script(R"(_G.v4:unmount())").valid(), "view unmounted cleanly");
  reg.ValidateInvariants();
}

void TestUiDocumentCacheUseInvalidationAndClear() {
  std::cout
      << "[CPU-09] UIRuntime document cache <Use>/main invalidation, deletion eviction, and ClearDocumentCaches\n";
  TempDirGuard tmp("oct_ui_doc_cache_clear_test");
  const auto draftOxml = tmp.dir / "assets/ui/draft.oxml";
  const auto badgeOxml = tmp.dir / "assets/ui/badge.oxml";
  const auto themeOss = tmp.dir / "assets/ui/theme.oss";

  WriteTempTextFile(themeOss, R"(#title_lbl { color: #00cc44; })");
  WriteTempTextFile(badgeOxml, R"(<Label ref="badge_lbl" text="BadgeV1" />)");
  WriteTempTextFile(draftOxml, R"(
    <OXML>
      <Style src="theme.oss" />
      <Use name="Badge" src="badge.oxml" />
      <Canvas width="800" height="600">
        <Label id="title_lbl" ref="title_lbl" text="DraftV1" />
        <Badge />
      </Canvas>
    </OXML>
  )");

  sol::state lua;
  Registry reg;
  TestUiBindingContext bindCtx(&reg);
  SetupUiTestRegistry(reg, lua, bindCtx, tmp.dir);
  auto& rt = reg.Get<UIRuntime>();

  Check(lua.safe_script(R"(_G.v1 = ui.mount("draft.oxml"); assert(_G.v1 ~= nil))").valid(), "initial mount succeeds");
  const auto initial = rt.GetDocumentCacheStats();

  // Modify ONLY <Use> badge.oxml (different content & size): badge invalidates while draft & style stay cached.
  WriteTempTextFile(badgeOxml, R"(<Label ref="badge_lbl" text="BadgeUpdatedV2" />)");
  BumpFileMtimeSeconds(badgeOxml, 2);
  Check(lua.safe_script(R"(_G.v1:unmount(); _G.v2 = ui.mount("draft.oxml"))").valid(),
        "mount after badge.oxml edit succeeds");
  const Entity badge2 = lua["v2"]["refs"]["badge_lbl"]["entity"].get<Entity>();
  CheckEq(reg.GetComponent<TextLabelComponent>(badge2).text, std::string("BadgeUpdatedV2"),
          "modified <Use> badge.oxml invalidates cache and renders updated text");
  const auto afterUseEdit = rt.GetDocumentCacheStats();
  CheckEq(afterUseEdit.oxmlMisses, initial.oxmlMisses + 1, "editing badge.oxml causes 1 OXML miss");
  CheckEq(afterUseEdit.oxmlHits, initial.oxmlHits + 1, "unchanged draft.oxml remains an OXML hit");
  CheckEq(afterUseEdit.ossMisses, initial.ossMisses, "editing badge.oxml causes 0 OSS misses");

  // Modify ONLY main draft.oxml: draft invalidates while badge & style stay cached.
  WriteTempTextFile(draftOxml, R"(
    <OXML>
      <Style src="theme.oss" />
      <Use name="Badge" src="badge.oxml" />
      <Canvas width="800" height="600">
        <Label id="title_lbl" ref="title_lbl" text="DraftUpdatedV2" />
        <Badge />
      </Canvas>
    </OXML>
  )");
  BumpFileMtimeSeconds(draftOxml, 4);
  Check(lua.safe_script(R"(_G.v2:unmount(); _G.v3 = ui.mount("draft.oxml"))").valid(),
        "mount after draft.oxml edit succeeds");
  const Entity title3 = lua["v3"]["refs"]["title_lbl"]["entity"].get<Entity>();
  CheckEq(reg.GetComponent<TextLabelComponent>(title3).text, std::string("DraftUpdatedV2"),
          "modified draft.oxml invalidates cache and renders updated text");

  // Deleting badge.oxml must evict stale cache entry rather than serving deleted file.
  std::error_code rmEc;
  std::filesystem::remove(badgeOxml, rmEc);
  Check(lua.safe_script(R"(_G.v3:unmount(); _G.v4 = ui.mount("draft.oxml"))").valid(),
        "mount with missing <Use> fails softly without crashing");
  Check(!rt.GetDiagnostics().lastParseOk, "deleted <Use> file invalidates cache and records error diagnostic");
  WriteTempTextFile(badgeOxml, R"(<Label ref="badge_lbl" text="BadgeRestored" />)");

  // ClearDocumentCaches empties all cached entries cleanly.
  rt.ClearDocumentCaches();
  const auto cleared = rt.GetDocumentCacheStats();
  CheckEq(cleared.oxmlEntryCount, std::size_t{0}, "ClearDocumentCaches clears OXML cache entries");
  CheckEq(cleared.ossEntryCount, std::size_t{0}, "ClearDocumentCaches clears OSS cache entries");
  Check(lua.safe_script(R"(_G.v4:unmount(); _G.v5 = ui.mount("draft.oxml"))").valid(),
        "remount after ClearDocumentCaches succeeds");
  CheckEq(rt.GetDocumentCacheStats().oxmlMisses, cleared.oxmlMisses + 2,
          "remount after ClearDocumentCaches re-parses draft + badge");
  Check(lua.safe_script(R"(_G.v5:unmount())").valid(), "final view unmounted");
  reg.ValidateInvariants();
}

void TestUiDocumentCacheAssetPakSource() {
  std::cout << "[CPU-09] UIRuntime OXML/OSS document cache with AssetPak source\n";
  TempDirGuard tmp("oct_ui_pak_cache_test");
  const auto mainOxml = tmp.dir / "assets/ui/pak_view.oxml";
  const auto styleOss = tmp.dir / "assets/ui/pak_style.oss";
  WriteTempTextFile(styleOss, R"(#pak_lbl { color: #33dd99; })");
  WriteTempTextFile(mainOxml, R"(
    <OXML>
      <Style src="pak_style.oss" />
      <Canvas width="640" height="360">
        <Label id="pak_lbl" ref="pak_lbl" text="FromPak" />
      </Canvas>
    </OXML>
  )");

  sol::state lua;
  Registry reg;
  TestUiBindingContext bindCtx(&reg);
  SetupUiTestRegistry(reg, lua, bindCtx, tmp.dir);
  auto& am = reg.Get<AssetManager>();
  auto& rt = reg.Get<UIRuntime>();

  const std::string pakPath = (tmp.dir / "asset_bundle.pak").string();
  Check(AssetPak::Pack(am.GetCatalog(), pakPath, tmp.dir.string()), "AssetPak::Pack succeeds for UI files");
  AssetPak pak;
  Check(pak.Open(pakPath), "AssetPak::Open succeeds");
  am.SetAssetPak(&pak);
  rt.ClearDocumentCaches();

  // Remove loose files so mounts MUST load from AssetPak and cache via pak key.
  std::error_code ec;
  std::filesystem::remove(mainOxml, ec);
  std::filesystem::remove(styleOss, ec);

  Check(lua.safe_script(R"(_G.pv1 = ui.mount("pak_view.oxml"); assert(_G.pv1 ~= nil))").valid(),
        "Mount #1 from AssetPak succeeds");
  const Entity lbl1 = lua["pv1"]["refs"]["pak_lbl"]["entity"].get<Entity>();
  CheckEq(reg.GetComponent<TextLabelComponent>(lbl1).text, std::string("FromPak"), "AssetPak OXML text loaded cleanly");
  CheckEq(static_cast<int>(reg.GetComponent<TextLabelComponent>(lbl1).color.g), 0xdd,
          "AssetPak OSS color loaded cleanly");

  const auto s1 = rt.GetDocumentCacheStats();
  CheckEq(s1.oxmlMisses, std::uint64_t{1}, "AssetPak Mount #1 incurs 1 OXML miss");
  CheckEq(s1.ossMisses, std::uint64_t{1}, "AssetPak Mount #1 incurs 1 OSS miss");

  Check(lua.safe_script(R"(_G.pv1:unmount(); _G.pv2 = ui.mount("pak_view.oxml"); assert(_G.pv2 ~= nil))").valid(),
        "Mount #2 from AssetPak succeeds");
  const auto s2 = rt.GetDocumentCacheStats();
  CheckEq(s2.oxmlMisses, std::uint64_t{1}, "AssetPak Mount #2 incurs 0 new OXML misses");
  CheckEq(s2.ossMisses, std::uint64_t{1}, "AssetPak Mount #2 incurs 0 new OSS misses");
  CheckEq(s2.oxmlHits, std::uint64_t{1}, "AssetPak Mount #2 records 1 OXML cache hit");
  CheckEq(s2.ossHits, std::uint64_t{1}, "AssetPak Mount #2 records 1 OSS cache hit");

  Check(lua.safe_script(R"(_G.pv2:unmount())").valid(), "AssetPak view unmounted");

  // Reopening the same AssetPak instance in-place with an identically sized archive must miss cache via OpenGeneration.
  WriteTempTextFile(styleOss, R"(#pak_lbl { color: #aa11ee; })");
  WriteTempTextFile(mainOxml, R"(
    <OXML>
      <Style src="pak_style.oss" />
      <Canvas width="640" height="360">
        <Label id="pak_lbl" ref="pak_lbl" text="PakRev2" />
      </Canvas>
    </OXML>
  )");
  const std::string pakPath2 = (tmp.dir / "asset_bundle_v2.pak").string();
  Check(AssetPak::Pack(am.GetCatalog(), pakPath2, tmp.dir.string()), "AssetPak::Pack v2 succeeds");
  std::filesystem::remove(mainOxml, ec);
  std::filesystem::remove(styleOss, ec);
  const std::uint64_t prevGen = pak.OpenGeneration();
  pak.Close();
  Check(pak.Open(pakPath2), "AssetPak in-place reopen succeeds");
  Check(pak.OpenGeneration() != prevGen && pak.OpenGeneration() != 0ULL,
        "AssetPak::OpenGeneration increments monotonically on in-place reopen");
  Check(lua.safe_script(R"(_G.pv3 = ui.mount("pak_view.oxml"); assert(_G.pv3 ~= nil))").valid(),
        "Mount #3 after AssetPak in-place reopen succeeds");
  const Entity lbl3 = lua["pv3"]["refs"]["pak_lbl"]["entity"].get<Entity>();
  CheckEq(reg.GetComponent<TextLabelComponent>(lbl3).text, std::string("PakRev2"),
          "Reopened same-size AssetPak invalidates OXML cache via OpenGeneration");
  CheckEq(static_cast<int>(reg.GetComponent<TextLabelComponent>(lbl3).color.r), 0xaa,
          "Reopened same-size AssetPak invalidates OSS cache via OpenGeneration");
  Check(lua.safe_script(R"(_G.pv3:unmount())").valid(), "Reopened AssetPak view unmounted");

  rt.ClearDocumentCaches();
  am.SetAssetPak(nullptr);
  pak.Close();
  reg.ValidateInvariants();
}

void TestUiRefreshKeyDependencyIndexSelectivity() {
  std::cout << "[CPU-09] RefreshKey dependency index selectivity without full entry copies\n";
  sol::state lua;
  Registry reg;
  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);
  GameConfig cfg{};
  cfg.windowWidth = 800;
  cfg.windowHeight = 600;
  reg.Set<GameConfig>(cfg);
  UIRuntime rt(&lua, &reg, nullptr);
  sol::table uiTbl = lua.create_table();
  rt.InstallLuaFunctions(uiTbl);
  lua["ui"] = uiTbl;

  // 32 unrelated bound labels + 1 target label + 16-item repeater.
  Check(lua.safe_script(R"(
    local vm_init = { hp = 10, max_hp = 100, items = {} }
    local xml_parts = {
      '<Canvas width="800" height="600"><Column>',
      '<Label ref="hp_lbl" text="{hp}/{max_hp}" />'
    }
    for i = 1, 32 do
      local k = "other_" .. tostring(i)
      vm_init[k] = i
      xml_parts[#xml_parts + 1] = '<Label text="{' .. k .. '}" />'
    end
    for i = 1, 16 do
      vm_init.items[i] = { name = "Item" .. tostring(i) }
    end
    xml_parts[#xml_parts + 1] = '<Column ref="rep_col"><Label each="item in {items}" text="{item.name}" /></Column>'
    xml_parts[#xml_parts + 1] = '</Column></Canvas>'
    _G.sel_vm = ui.observable(vm_init)
    _G.sel_view = ui.mount(table.concat(xml_parts), { context = _G.sel_vm })
  )",
                        sol::script_pass_on_error)
            .valid(),
        "selective dependency index fixture mounts cleanly");

  const Entity hpEnt = lua["sel_view"]["refs"]["hp_lbl"]["entity"].get<Entity>();
  const Entity repColEnt = lua["sel_view"]["refs"]["rep_col"]["entity"].get<Entity>();
  const auto repBefore = reg.GetChildren(repColEnt);
  CheckEq(repBefore.size(), std::size_t{16}, "repeater spawned 16 items");

  rt.ResetReactiveRefreshStats();
  Check(lua.safe_script(R"(
    for v = 11, 20 do
      _G.sel_vm.hp = v
    end
  )",
                        sol::script_pass_on_error)
            .valid(),
        "10 keyed hp updates executed");
  CheckEq(reg.GetComponent<TextLabelComponent>(hpEnt).text, std::string("20/100"),
          "target hp label updated accurately across 10 writes");
  const auto selStats = rt.GetReactiveRefreshStats();
  CheckEq(selStats.keyedRefreshCalls, std::uint64_t{10}, "recorded 10 keyed RefreshKey calls");
  // Each keyed update touches ONLY 1 matching hp entry + 1 outer repeater dispatch (20 total vs 340+ unindexed).
  Check(selStats.entriesEvaluated <= std::uint64_t{20},
        "indexed RefreshKey evaluates only matching entries + repeater check (skips 32 unrelated labels)");
  const auto repAfter = reg.GetChildren(repColEnt);
  CheckEq(repAfter.size(), std::size_t{16}, "repeater item count unchanged across hp updates");
  CheckEq(repAfter.front().id, repBefore.front().id, "repeater items were not respawned by unrelated key updates");

  Check(lua.safe_script("_G.sel_view:unmount()").valid(), "selective view unmounted cleanly");
  reg.ValidateInvariants();
}

void TestUiRefreshKeyTransitiveAndReentrantChains() {
  std::cout << "[CPU-09] RefreshKey transitive producesKey and chained re-entrant observable updates\n";
  sol::state lua;
  Registry reg;
  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);
  GameConfig cfg{};
  cfg.windowWidth = 800;
  cfg.windowHeight = 600;
  reg.Set<GameConfig>(cfg);
  UIRuntime rt(&lua, &reg, nullptr);
  sol::table uiTbl = lua.create_table();
  rt.InstallLuaFunctions(uiTbl);
  lua["ui"] = uiTbl;

  Check(lua.safe_script(R"(
    _G.chain_vm = ui.observable({
      raw = 5,
      seed = 1,
      derived = 0,
      loop_val = 0,
      manual_val = "Init",
      nested = { tag = "T0" }
    })
    _G.loop_hits = 0
    _G.arm_loop = false

    ui.register_widget("ChainBridge", {
      props = { v = "0" },
      template = "<Label ref='bridge_lbl' text='B:{v}' />",
      on_prop_changed = function(ctx, k, val)
        _G.chain_vm.derived = tonumber(val) * 3
        _G.chain_vm.nested.tag = "T" .. tostring(val)
      end
    })

    ui.register_widget("ManualRefresher", {
      props = { trigger = "0" },
      template = "<Panel />",
      on_prop_changed = function(ctx, k, val)
        if tostring(val) == "9" and _G.chain_view then
          _G.chain_vm.__raw.manual_val = "RefreshedFromReentrant"
          _G.chain_view:refresh()
        end
      end
    })

    ui.register_widget("LoopGuardWidget", {
      props = { n = "0" },
      template = "<Panel />",
      on_prop_changed = function(ctx, k, val)
        if not _G.arm_loop then return end
        _G.loop_hits = _G.loop_hits + 1
        _G.chain_vm.loop_val = tonumber(val) + 1
      end
    })

    _G.chain_view = ui.mount([[
      <OXML>
        <Use name="InnerBadge" src="&lt;OXML&gt;&lt;Param name='x' default='0' /&gt;&lt;Label ref='deep_lbl' text='Deep:{x}' /&gt;&lt;/OXML&gt;" />
        <Use name="OuterWrap" src="&lt;OXML&gt;&lt;Param name='v' default='0' /&gt;&lt;InnerBadge x='{v}' /&gt;&lt;/OXML&gt;" />
        <Canvas width="600" height="400">
          <Column>
            <OuterWrap v="{raw}" />
            <ChainBridge v="{seed}" />
            <ManualRefresher trigger="{seed}" />
            <LoopGuardWidget n="{loop_val}" />
            <Label ref="derived_lbl" text="D:{derived}" />
            <Label ref="nested_lbl" text="N:{nested.tag}" />
            <Label ref="manual_lbl" text="M:{manual_val}" />
          </Column>
        </Canvas>
      </OXML>
    ]], { context = _G.chain_vm })
  )",
                        sol::script_pass_on_error)
            .valid(),
        "transitive and re-entrant refresh fixture mounts cleanly");

  const Entity deepEnt = lua["chain_view"]["refs"]["deep_lbl"]["entity"].get<Entity>();
  const Entity bridgeEnt = lua["chain_view"]["refs"]["bridge_lbl"]["entity"].get<Entity>();
  const Entity derivedEnt = lua["chain_view"]["refs"]["derived_lbl"]["entity"].get<Entity>();
  const Entity nestedEnt = lua["chain_view"]["refs"]["nested_lbl"]["entity"].get<Entity>();
  const Entity manualEnt = lua["chain_view"]["refs"]["manual_lbl"]["entity"].get<Entity>();

  CheckEq(reg.GetComponent<TextLabelComponent>(deepEnt).text, std::string("Deep:5"),
          "initial 2-hop transitive <Use> label renders");

  Check(lua.safe_script("_G.chain_vm.raw = 77").valid(), "transitive raw update executes");
  CheckEq(reg.GetComponent<TextLabelComponent>(deepEnt).text, std::string("Deep:77"),
          "2-hop transitive producesKey (raw -> v -> x) updates nested <Use> label");

  Check(lua.safe_script("_G.chain_vm.seed = 7").valid(), "re-entrant same-observable and child-observable chain runs");
  CheckEq(reg.GetComponent<TextLabelComponent>(bridgeEnt).text, std::string("B:7"),
          "custom widget template label updated via producesKey");
  CheckEq(reg.GetComponent<TextLabelComponent>(derivedEnt).text, std::string("D:21"),
          "re-entrant mutation of same observable updated dependent label");
  CheckEq(reg.GetComponent<TextLabelComponent>(nestedEnt).text, std::string("N:T7"),
          "re-entrant mutation of nested child observable updated dependent label");

  Check(lua.safe_script("_G.chain_vm.seed = 9").valid(), "re-entrant view:refresh() executes cleanly");
  CheckEq(reg.GetComponent<TextLabelComponent>(manualEnt).text, std::string("M:RefreshedFromReentrant"),
          "queued re-entrant view:refresh() updated non-observable backing field");

  Check(lua.safe_script("_G.arm_loop = true; _G.loop_hits = 0; _G.chain_vm.loop_val = 1").valid(),
        "self-looping re-entrant observable terminates cleanly");
  const int loopHits = lua["loop_hits"].get<int>();
  Check(loopHits >= 2 && loopHits <= 20, "self-looping re-entrant observable is bounded by re-entrancy guard");

  Check(lua.safe_script("_G.chain_view:unmount()").valid(), "chain view unmounted cleanly");

  // Unmounting a view from inside a custom widget on_prop_changed callback during indexed RefreshKey must stay safe.
  Check(lua.safe_script(R"(
    _G.unmount_vm = ui.observable({ armed = 0 })
    _G.unmount_cb_fired = 0
    ui.register_widget("SelfUnmountWidget", {
      props = { flag = "0" },
      template = "<Label text='U:{flag}' />",
      on_prop_changed = function(ctx, k, val)
        if tostring(val) == "1" and _G.unmount_view then
          _G.unmount_cb_fired = _G.unmount_cb_fired + 1
          _G.unmount_view:unmount()
        end
      end
    })
    _G.unmount_view = ui.mount([[
      <OXML>
        <Canvas width="400" height="200">
          <SelfUnmountWidget flag="{armed}" />
          <Label text="After:{armed}" />
        </Canvas>
      </OXML>
    ]], { context = _G.unmount_vm })
    _G.unmount_vm.armed = 1
    _G.unmount_vm.armed = 2
  )",
                        sol::script_pass_on_error)
            .valid(),
        "unmounting view inside on_prop_changed during indexed RefreshKey executes safely");
  CheckEq(lua["unmount_cb_fired"].get<int>(), 1, "self-unmount on_prop_changed fired once and detached cleanly");
  reg.ValidateInvariants();
}

}  // namespace

OCTARINE_TEST_SUITE(UILayoutTest) {
  TestRenderKeySizeAndTextSortOrder();
  TestUnitsMarginsAndSpaceBetween();
  TestIntrinsicAutoSizingAndVisibility();
  TestScissorClippingAndProgressBarTrack();
  TestNineSliceEmission();
  TestPhase2FocusZOrderClipAndStyleStates();
  TestPhase3OxmlAndOssParsers();
  TestPhase4UnifiedSpineMountBindingsAndWidgets();
  TestFieldReportRegressionsAndWrapping();
  TestQ1DebugWireframeAndAudioHooks();
  TestQ1GridAndFlexWrapAndSlots();
  TestSceneClearAndMenuLifecycleNoDoubleBlam();
  TestTextOutlineAndShadowRenderQueueEmission();
  TestTextOutlineAndShadowOxmlAndLuaBindings();
  TestPointerEventsStopBlocksHoverClickAndWheel();
  TestViewSetInertSuspendsInputAndPreservesVisuals();
  TestCheckedHoverPressPseudoStatesAndControllerParenStrip();
  TestGamepadAndFocusNavigationFixes();
  TestOxmlGamepadOnFocusBorderWidthAndHotplug();
  TestLuaFocusApiAnalogSliderAndScrollFallback();
  TestPixelSnappingNineSliceClampAndSharpText();
  TestUiScaleResolution();
  TestUiScaleModePolicy();
  TestUiLayoutDynamicScalingAndReversibleResize();
  TestNineSliceUiScaleBorders();
  TestRenderTextUiScaleNoDoubleWrapAndWorldUnscaled();
  TestFontStoreAndMeasureCacheLru();
  TestGlyphAtlasIntegerScaleAndRenderTextTwoLevelCache();
  TestUiHotReloadImportsParamsAndDiagnostics();
  TestUiRuntimeAutoAssetAcquireAndRelease();
  TestStage12NestedObservableAndSetPathValue();
  TestRepeaterPreservesSiblingOrderAcrossRebuilds();
#ifndef OCTARINE_SHIPPED
  TestUiPreviewerCatalogIsolationAndDevLua();
  TestUiPreviewerAuditRulesAndBackdrops();
  TestUiPreviewerHeadlessGameCliCaptureAndDispatch();
  TestUiPreviewCliFlagParsing();
  TestStage12OxmlContractInspection();
  TestStage12AutoSeedingAndLiveEdits();
  TestStage12HotReloadPresetsAndErrorRecovery();
  TestStage12NestedRepeatersDisabledAndIconHints();
  TestStage12PartialMocksContractLintAndDevLua();
  TestStage13ViewportSimulatorAndFontLegibility();
  TestStage13NamedPresetsStressAndControllerGuard();
  TestStage13BatchMatrixAndDevLua();
  TestStage13CliFlagsAndHeadlessMatrix();
  TestPreviewerPreservesControllerOnSidecarAndPresetSaves();
  TestUiPreviewerMinFontPxAndSteamDeckPreset();
#endif
  TestImageSrcAndProgressBarFillColorAliases();
  TestBatchDUIRuntimeLifecycleExprAndSelectiveRefresh();
  TestDeclarativeOxmlMaterialIdBindings();
  TestUiDocumentCacheHitsAndInvalidation();
  TestUiDocumentCacheUseInvalidationAndClear();
  TestUiDocumentCacheAssetPakSource();
  TestUiRefreshKeyDependencyIndexSelectivity();
  TestUiRefreshKeyTransitiveAndReentrantChains();
  return octarine::test::ReportSummary("UILayoutTest");
}
