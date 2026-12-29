#include <benchmark/benchmark.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "BenchCommon.h"
#include "Components/SquarePrimitiveComponent.h"
#include "Components/TextLabelComponent.h"
#include "Components/UICanvasComponent.h"
#include "Components/UIClipComponent.h"
#include "Components/UIFlexComponent.h"
#include "Components/UILayoutBoxComponent.h"
#include "Components/UIRectComponent.h"
#include "ECS/Registry.h"
#include "Game/GameConfig.h"
#include "Renderer/RenderQueue.h"
#include "Systems/RenderUIPrimitiveSystem.h"
#include "Systems/UILayoutMetrics.h"
#include "Systems/UILayoutSystem.h"
#include "UI/OssParser.h"
#include "UI/OxmlParser.h"
#include "UI/UIRuntime.h"

namespace {

constexpr const char* kBenchOxmlDoc = R"(
<OXML>
  <Style src="ui/theme.oss" />
  <Use name="Card" src="ui/card.oxml" />
  <Param name="title" default="Inventory" />
  <Canvas id="hud" width="1280px" height="720px">
    <Column class="panel primary" width="100%" height="100%" padding="16 24" gap="8">
      <Row class="header" height="48px" justify="space-between" align="center">
        <Label ref="header" text="{title}" font="default-20" />
        <Label text="HP: {hp}/{maxHp}" font="default-20" />
      </Row>
      <ProgressBar ref="hpBar" value="{hp / maxHp}" width="320px" height="20px" />
      <Row gap="8" height="36px">
        <Button id="play-btn" class="primary" text="Play &amp; Win" on-click="onPlay" width="140px" height="36px" />
        <Button class="secondary" text="Options" width="140px" height="36px" />
        <Button class="secondary" text="Quit" width="140px" height="36px" />
      </Row>
      <Grid columns="4" gap="8" width="100%" height="1fr">
        <Panel each="item, idx in {items}" class="slot" width="64px" height="64px">
          <Label text="{item}" />
        </Panel>
      </Grid>
    </Column>
  </Canvas>
</OXML>
)";

constexpr const char* kBenchMountOxmlDoc = R"(
<OXML>
  <Param name="title" default="Inventory" />
  <Canvas id="hud" width="1280px" height="720px">
    <Column class="panel primary" width="100%" height="100%" padding="16 24" gap="8">
      <Row class="header" height="48px" justify="space-between" align="center">
        <Label ref="header" text="{title}" font="default-20" />
        <Label text="HP: {hp}/{maxHp}" font="default-20" />
      </Row>
      <ProgressBar ref="hpBar" value="{hp / maxHp}" width="320px" height="20px" />
      <Row gap="8" height="36px">
        <Button id="play-btn" class="primary" text="Play &amp; Win" on-click="onPlay" width="140px" height="36px" />
        <Button class="secondary" text="Options" width="140px" height="36px" />
        <Button class="secondary" text="Quit" width="140px" height="36px" />
      </Row>
      <Grid columns="4" gap="8" width="100%" height="1fr">
        <Panel each="item, idx in {items}" class="slot" width="64px" height="64px">
          <Label text="{item}" />
        </Panel>
      </Grid>
    </Column>
  </Canvas>
</OXML>
)";

constexpr const char* kBenchOssDoc = R"(
:root {
  --gold: #FFD166;
  --panel-bg: rgba(20, 16, 28, 0.9);
  --btn-h: 36px;
}
Button {
  height: var(--btn-h);
  background-color: #2A223E;
  border-color: #4A3E6D;
  border-width: 1px;
  color: #FFFFFF;
}
.primary {
  background-color: #3B2F5E;
}
.secondary {
  background-color: #241D38;
}
#play-btn {
  width: 160px;
}
Button:hover {
  background-color: #524382;
  border-color: var(--gold);
}
Button:active {
  background-color: #1F1833;
}
Button:checked {
  background-color: var(--gold);
}
)";

class StubGlyphMetricsProvider final : public octarine::ui::IGlyphMetricsProvider {
 public:
  bool linearScaleMode = false;
  bool hasAtlas = false;
  int atlasLineSkip = 18;
  bool hasBaseFont = false;
  const void* fontHandle = reinterpret_cast<const void*>(0x2000);
  std::uint64_t fontGeneration = 1;
  float baseSizePx = 16.0F;

  [[nodiscard]] bool IsLinearScaleMode() const noexcept override { return linearScaleMode; }
  [[nodiscard]] bool HasLoadedGlyphAtlas(const std::string& /*fontId*/) const override { return hasAtlas; }
  [[nodiscard]] int AtlasLineSkip(const std::string& /*fontId*/) const override { return atlasLineSkip; }

  [[nodiscard]] bool QueryAtlasGlyph(const std::string& /*fontId*/, const std::uint32_t codepoint,
                                     octarine::ui::AtlasGlyphMetrics& outGlyph) const override {
    if (!hasAtlas) return false;
    if (codepoint == ' ') {
      outGlyph.advance = 5.0F;
    } else if (codepoint == 'i' || codepoint == 'l' || codepoint == '1') {
      outGlyph.advance = 6.0F;
    } else if (codepoint >= 0x80U) {
      outGlyph.advance = 10.0F;
    } else {
      outGlyph.advance = 8.5F;
    }
    return true;
  }

  [[nodiscard]] float QueryAtlasKerning(const std::string& /*fontId*/, const std::uint32_t prevCodepoint,
                                        const std::uint32_t codepoint) const override {
    if ((prevCodepoint == 'A' && codepoint == 'V') || (prevCodepoint == 'T' && codepoint == 'o')) {
      return -1.0F;
    }
    return 0.0F;
  }

  [[nodiscard]] bool QueryBaseFont(const std::string& /*fontId*/,
                                   octarine::ui::FontMetricsIdentity& outIdentity) const override {
    if (!hasBaseFont) return false;
    outIdentity.handle = fontHandle;
    outIdentity.generation = fontGeneration;
    outIdentity.baseSizePx = baseSizePx;
    return true;
  }

  [[nodiscard]] bool MeasureScaledText(const std::string& /*fontId*/, const float effScale, const std::string& text,
                                       const bool wrapped, const int wrapWidth, int& outWidth,
                                       int& outHeight) const override {
    const float charW = baseSizePx * 0.55F * effScale;
    const float rawW = static_cast<float>(text.size()) * charW;
    if (wrapped && wrapWidth > 0 && rawW > static_cast<float>(wrapWidth)) {
      const int lines = static_cast<int>(rawW / static_cast<float>(wrapWidth)) + 1;
      outWidth = wrapWidth;
      outHeight = static_cast<int>(static_cast<float>(lines) * baseSizePx * effScale);
    } else {
      outWidth = static_cast<int>(rawW);
      outHeight = static_cast<int>(baseSizePx * effScale);
    }
    return true;
  }
};

std::vector<TextLabelComponent> MakeBenchTextLabels(const int n) {
  std::vector<TextLabelComponent> labels;
  labels.reserve(static_cast<std::size_t>(n));
  for (int i = 0; i < n; ++i) {
    TextLabelComponent lbl{};
    lbl.fontId = (i % 3 == 0) ? "ui-20" : "ui-16";
    if (i % 4 == 0) {
      lbl.text = "Units: " + std::to_string(1200 + i) + "  Score: " + std::to_string(50000 + i * 7);
    } else if (i % 4 == 1) {
      lbl.text = "Wave " + std::to_string((i % 20) + 1) + " - Total Count " + std::to_string(i * 13);
    } else if (i % 4 == 2) {
      lbl.text = "Progress: " + std::to_string(i) + " \xC3\x89lan +15%";
    } else {
      lbl.text = "Upgrade Rank " + std::to_string((i % 5) + 1) + " (Bonus +" + std::to_string(i % 99) + "%)";
    }
    labels.push_back(std::move(lbl));
  }
  return labels;
}

void PopulateFlexHierarchy(Registry& registry, const int totalWidgets) {
  GameConfig cfg{};
  cfg.windowWidth = 1920;
  cfg.windowHeight = 1080;
  registry.Set<GameConfig>(cfg);
  // Each panel + item emits fill, track, and 4 border lines (up to 6 RenderKeys per widget).
  registry.Set<RenderQueue>(RenderQueue(static_cast<std::size_t>(totalWidgets) * 8 + 256));

  const Entity canvas = registry.CreateEntityWithBundle(
      UICanvasComponent(true, 1920.0f, 1080.0f, 5),
      UIFlexComponent(FlexDirection::Column, 8.0f, 16.0f, FlexAlign::Stretch, FlexAlign::Start));

  const int panels = std::max(1, totalWidgets / 16);
  const int itemsPerPanel = std::max(1, totalWidgets / panels);

  for (int p = 0; p < panels; ++p) {
    UILayoutBoxComponent panelBox;
    panelBox.SetWidthPercent(100.0f);
    panelBox.SetHeightFr(1.0f);
    UIFlexComponent panelFlex(FlexDirection::Row, 6.0f, 8.0f, FlexAlign::Center, FlexAlign::SpaceBetween);
    panelFlex.wrap = true;
    SquarePrimitiveComponent panelSq;
    panelSq.color = {28, 24, 38, 240};
    panelSq.borderThickness = 1.0f;
    panelSq.borderColor = {80, 70, 110, 255};

    const Entity panel =
        registry.CreateEntityWithBundle(panelBox, panelFlex, panelSq, UIClipComponent{}, UIRectComponent{});
    registry.SetParent(panel, canvas);

    for (int i = 0; i < itemsPerPanel; ++i) {
      UILayoutBoxComponent itemBox;
      if (i % 3 == 0) {
        itemBox.SetWidthFr(1.0f);
      } else if (i % 3 == 1) {
        itemBox.SetWidthPercent(20.0f);
      } else {
        itemBox.SetWidthPx(96.0f);
      }
      itemBox.SetHeightPx(32.0f);
      itemBox.SetMargin(2.0f);

      SquarePrimitiveComponent itemSq;
      itemSq.color = {55, 45, 80, 255};
      itemSq.trackColor = {20, 16, 30, 255};
      itemSq.fillRatio = 0.75f;
      itemSq.borderThickness = 1.0f;

      const Entity item = registry.CreateEntityWithBundle(itemBox, itemSq, UIRectComponent{});
      registry.SetParent(item, panel);
    }
  }
}

void PopulateFlexTextHierarchy(Registry& registry, const int totalWidgets) {
  GameConfig cfg{};
  cfg.windowWidth = 1280;
  cfg.windowHeight = 720;
  registry.Set<GameConfig>(cfg);
  registry.Set<RenderQueue>(RenderQueue(static_cast<std::size_t>(totalWidgets) * 8 + 256));

  const Entity canvas = registry.CreateEntityWithBundle(
      UICanvasComponent(true, 1280.0f, 720.0f, 5),
      UIFlexComponent(FlexDirection::Column, 6.0f, 12.0f, FlexAlign::Stretch, FlexAlign::Start));

  const int panels = std::max(1, totalWidgets / 8);
  const int labelsPerPanel = std::max(1, totalWidgets / panels);
  int seq = 0;

  for (int p = 0; p < panels; ++p) {
    UILayoutBoxComponent panelBox;
    panelBox.SetWidthPx(420.0f);
    panelBox.heightUnit = UIUnit::Auto;
    UIFlexComponent panelFlex(FlexDirection::Column, 4.0f, 8.0f, FlexAlign::Stretch, FlexAlign::Start);
    SquarePrimitiveComponent panelSq;
    panelSq.color = {24, 20, 34, 230};

    const Entity panel = registry.CreateEntityWithBundle(panelBox, panelFlex, panelSq, UIRectComponent{});
    registry.SetParent(panel, canvas);

    for (int i = 0; i < labelsPerPanel; ++i) {
      UILayoutBoxComponent labelBox;
      labelBox.widthUnit = UIUnit::Auto;
      labelBox.heightUnit = UIUnit::Auto;
      labelBox.SetMargin(2.0f);

      TextLabelComponent lbl{};
      lbl.fontId = (seq % 2 == 0) ? "ui-16" : "ui-14";
      if (seq % 3 == 0) {
        lbl.wrapToRect = true;
        lbl.text = "Recruit nearby units along the active route to expand your squad and unlock upgrade tiers (" +
                   std::to_string(seq) + ").";
      } else {
        lbl.text = "Squad " + std::to_string(seq) + ": HP 420 / 500";
      }

      const Entity item = registry.CreateEntityWithBundle(labelBox, lbl, UIRectComponent{});
      registry.SetParent(item, panel);
      ++seq;
    }
  }
}

void BM_UILayout_FlexTree(benchmark::State& state) {
  const auto n = static_cast<int>(state.range(0));
  Registry registry;
  PopulateFlexHierarchy(registry, n);
  UILayoutSystem layoutSys;
  layoutSys(ContextFacade(&registry, 0.016f, nullptr, nullptr));

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(static_cast<double>(n));

  for (auto _ : state) {
    registry.Get<RenderQueue>().Clear();
    layoutSys(ContextFacade(&registry, 0.016f, nullptr, nullptr));
  }

  allocScope.Stop();
  hwScope.Stop();
  bench::ReportPerEntity(state, static_cast<double>(n));
  state.counters["ns_per_widget"] = benchmark::Counter(static_cast<double>(state.iterations()) * static_cast<double>(n),
                                                       benchmark::Counter::kIsRate | benchmark::Counter::kInvert);
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_UILayout_FlexTree)->Name("Sys/UI/LayoutFlexTree")->Arg(64)->Arg(256)->Arg(1024);

void BM_UI_LayoutFlexWithText(benchmark::State& state) {
  const auto n = static_cast<int>(state.range(0));
  Registry registry;
  PopulateFlexTextHierarchy(registry, n);
  UILayoutSystem layoutSys;
  layoutSys(ContextFacade(&registry, 0.016f, nullptr, nullptr));

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(static_cast<double>(n));

  for (auto _ : state) {
    registry.Get<RenderQueue>().Clear();
    layoutSys(ContextFacade(&registry, 0.016f, nullptr, nullptr));
  }

  allocScope.Stop();
  hwScope.Stop();
  bench::ReportPerEntity(state, static_cast<double>(n));
  state.counters["ns_per_widget"] = benchmark::Counter(static_cast<double>(state.iterations()) * static_cast<double>(n),
                                                       benchmark::Counter::kIsRate | benchmark::Counter::kInvert);
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_UI_LayoutFlexWithText)->Name("Sys/UI/LayoutFlexWithText")->Arg(64)->Arg(256)->Arg(1024);

void BM_UI_TextMeasureAtlas(benchmark::State& state) {
  const auto n = static_cast<int>(state.range(0));
  StubGlyphMetricsProvider provider;
  provider.hasAtlas = true;
  provider.atlasLineSkip = 18;
  const auto labels = MakeBenchTextLabels(n);

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(static_cast<double>(n));

  for (auto _ : state) {
    float accW = 0.0F;
    for (const auto& lbl : labels) {
      const glm::vec2 sz = octarine::ui::MeasureTextLabel(provider, lbl, 0, 1.0F);
      accW += sz.x + sz.y;
    }
    benchmark::DoNotOptimize(accW);
  }

  allocScope.Stop();
  hwScope.Stop();
  bench::ReportPerEntity(state, static_cast<double>(n));
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_UI_TextMeasureAtlas)->Name("Sys/UI/TextMeasureAtlas")->Arg(64)->Arg(256)->Arg(1024);

// Exercises octarine::ui::TextMeasureCache LRU lookup & miss/insert churn through MeasureTtfFontText.
// Args: {labels per iter, hit_pct (100 = steady cache hits, 50 = mixed, 0 = full eviction churn)}.
void BM_UI_TextMeasureCacheHitMiss(benchmark::State& state) {
  const auto n = static_cast<int>(state.range(0));
  const auto hitPct = static_cast<int>(state.range(1));
  StubGlyphMetricsProvider provider;
  provider.hasAtlas = false;
  provider.hasBaseFont = true;
  provider.baseSizePx = 16.0F;

  // Bounded LRU smaller than the miss pool forces real eviction & re-insertion on hit_pct < 100.
  const auto cacheCap = static_cast<std::size_t>(std::max(32, n));
  octarine::ui::TextMeasureCache cache(cacheCap);

  const auto hotLabels = MakeBenchTextLabels(n);
  // Pre-build a pool of unique dynamic labels outside the timed loop so std::string formatting
  // is not charged to TextMeasureCache.
  const int coldPoolSize = std::max(n * 4, 256);
  std::vector<TextLabelComponent> coldPool;
  coldPool.reserve(static_cast<std::size_t>(coldPoolSize));
  for (int i = 0; i < coldPoolSize; ++i) {
    TextLabelComponent lbl{};
    lbl.fontId = "ui-16";
    lbl.text = "DMG #" + std::to_string(100000 + i) + " CRIT";
    coldPool.push_back(std::move(lbl));
  }

  // Warm the hot set into the LRU cache.
  for (const auto& lbl : hotLabels) {
    static_cast<void>(octarine::ui::MeasureTtfFontText(provider, lbl, 1.0F, false, 0, cache));
  }

  const int hotCount = (n * hitPct) / 100;
  std::size_t coldCursor = 0;

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(static_cast<double>(n));

  for (auto _ : state) {
    float accW = 0.0F;
    for (int i = 0; i < hotCount; ++i) {
      const glm::vec2 sz =
          octarine::ui::MeasureTtfFontText(provider, hotLabels[static_cast<std::size_t>(i)], 1.0F, false, 0, cache);
      accW += sz.x;
    }
    for (int i = hotCount; i < n; ++i) {
      const glm::vec2 sz = octarine::ui::MeasureTtfFontText(provider, coldPool[coldCursor], 1.0F, false, 0, cache);
      coldCursor = (coldCursor + 1U) % coldPool.size();
      accW += sz.x;
    }
    benchmark::DoNotOptimize(accW);
  }

  allocScope.Stop();
  hwScope.Stop();
  state.counters["cache_entries"] = static_cast<double>(cache.Size());
  bench::ReportPerEntity(state, static_cast<double>(n));
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_UI_TextMeasureCacheHitMiss)
    ->Name("Sys/UI/TextMeasureCacheHitMiss")
    ->ArgNames({"n", "hit_pct"})
    ->ArgsProduct({{64, 256}, {100, 50, 0}});

void BM_UIRenderPrimitive_Tree(benchmark::State& state) {
  const auto n = static_cast<int>(state.range(0));
  Registry registry;
  PopulateFlexHierarchy(registry, n);
  UILayoutSystem layoutSys;
  layoutSys(ContextFacade(&registry, 0.016f, nullptr, nullptr));
  RenderUIPrimitiveSystem renderSys;

  // Warm-up pass initializes query & queue scratch.
  registry.Get<RenderQueue>().Clear();
  renderSys(ContextFacade(&registry, 0.016f, nullptr, nullptr));

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(static_cast<double>(n));

  for (auto _ : state) {
    auto& rq = registry.Get<RenderQueue>();
    rq.Clear();
    renderSys(ContextFacade(&registry, 0.016f, nullptr, nullptr));
    benchmark::DoNotOptimize(rq.Size());
  }

  allocScope.Stop();
  hwScope.Stop();
  bench::ReportPerEntity(state, static_cast<double>(n));
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_UIRenderPrimitive_Tree)->Name("Sys/UI/RenderPrimitives")->Arg(64)->Arg(256)->Arg(1024);

void BM_UIOxml_Parse(benchmark::State& state) {
  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(0.0);

  for (auto _ : state) {
    auto res = OxmlParser::Parse(kBenchOxmlDoc);
    benchmark::DoNotOptimize(res.ok);
    benchmark::DoNotOptimize(res.document.roots.size());
  }

  allocScope.Stop();
  hwScope.Stop();
  state.SetItemsProcessed(static_cast<std::int64_t>(state.iterations()));
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_UIOxml_Parse)->Name("Misc/UI/OxmlParse");

void BM_UIOss_ParseAndResolve(benchmark::State& state) {
  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(0.0);

  for (auto _ : state) {
    auto res = OssParser::Parse(kBenchOssDoc);
    auto style = res.stylesheet.Resolve("Button", {"primary"}, "play-btn", {{"margin", "4 8"}});
    auto patch = style.BuildStyleStateComponent();
    benchmark::DoNotOptimize(patch);
  }

  allocScope.Stop();
  hwScope.Stop();
  state.SetItemsProcessed(static_cast<std::int64_t>(state.iterations()));
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_UIOss_ParseAndResolve)->Name("Misc/UI/OssParseAndResolve");

void BM_UIRuntime_ReactiveRefresh(benchmark::State& state) {
  const auto repeaterCount = static_cast<int>(state.range(0));
  // Declare sol::state before Registry and UIRuntime so mounted view/component Lua refs unwind first.
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);

  Registry registry;
  GameConfig cfg{};
  cfg.windowWidth = 1280;
  cfg.windowHeight = 720;
  registry.Set<GameConfig>(cfg);

  UIRuntime uiRuntime(&lua, &registry, nullptr);
  sol::table uiTbl = lua.create_table();
  uiRuntime.InstallLuaFunctions(uiTbl);
  lua["ui"] = uiTbl;
  lua["bench_xml"] = kBenchMountOxmlDoc;
  lua["item_count"] = repeaterCount;

  lua.script(R"(
    local list = {}
    for i = 1, item_count do
      list[i] = "Item " .. tostring(i)
    end
    vm = ui.observable({
      title = "Backpack",
      hp = 85,
      maxHp = 100,
      items = list
    })
    view = ui.mount(bench_xml, { context = vm })
  )");

  int hpVal = 85;
  lua["vm"]["hp"] = 86;

  const auto widgetsPerIter = static_cast<double>(repeaterCount + 5);
  bench::AllocScope allocScope;
  bench::LuaMemoryScope luaScope(lua.lua_state());
  bench::HwCounterScope hwScope(widgetsPerIter);

  for (auto _ : state) {
    hpVal = (hpVal % 100) + 1;
    lua["vm"]["hp"] = hpVal;
  }

  allocScope.Stop();
  luaScope.Stop();
  hwScope.Stop();

  bench::ReportPerEntity(state, widgetsPerIter);
  allocScope.Report(state);
  luaScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_UIRuntime_ReactiveRefresh)->Name("Sys/UI/ReactiveRefresh")->Arg(8)->Arg(32);

}  // namespace
