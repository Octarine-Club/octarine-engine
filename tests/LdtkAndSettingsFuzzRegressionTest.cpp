#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "Game/UserSettings.h"
#include "TestHarness.h"
#include "Tilemap/LdtkParser.h"
#include "Tilemap/TilemapBuilder.h"

using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

std::vector<uint8_t> MakePngHeader(const uint32_t ihdrLen, const uint32_t width, const uint32_t height) {
  std::vector<uint8_t> buf = {0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au, 0, 0, 0, 0,
                              'I',   'H', 'D', 'R', 0,     0,     0,     0,     0, 0, 0, 0};
  buf[8] = static_cast<uint8_t>((ihdrLen >> 24u) & 0xFFu);
  buf[9] = static_cast<uint8_t>((ihdrLen >> 16u) & 0xFFu);
  buf[10] = static_cast<uint8_t>((ihdrLen >> 8u) & 0xFFu);
  buf[11] = static_cast<uint8_t>(ihdrLen & 0xFFu);
  buf[16] = static_cast<uint8_t>((width >> 24u) & 0xFFu);
  buf[17] = static_cast<uint8_t>((width >> 16u) & 0xFFu);
  buf[18] = static_cast<uint8_t>((width >> 8u) & 0xFFu);
  buf[19] = static_cast<uint8_t>(width & 0xFFu);
  buf[20] = static_cast<uint8_t>((height >> 24u) & 0xFFu);
  buf[21] = static_cast<uint8_t>((height >> 16u) & 0xFFu);
  buf[22] = static_cast<uint8_t>((height >> 8u) & 0xFFu);
  buf[23] = static_cast<uint8_t>(height & 0xFFu);
  return buf;
}

void TestLdtkProbePngHeaderValidation() {
  using namespace octarine::tilemap;
  std::cout << "[fuzz-reg] LdtkParser::ProbePngHeaderSize validation\n";

  float w = 0.0f;
  float h = 0.0f;
  const auto valid = MakePngHeader(13u, 512u, 256u);
  Check(LdtkParser::ProbePngHeaderSize(valid.data(), valid.size(), w, h), "ProbePngHeaderSize accepts valid PNG IHDR");
  Check(std::abs(w - 512.0f) < 0.01f && std::abs(h - 256.0f) < 0.01f, "ProbePngHeaderSize decodes 512x256");

  Check(!LdtkParser::ProbePngHeaderSize(nullptr, 24u, w, h), "ProbePngHeaderSize rejects nullptr");
  Check(!LdtkParser::ProbePngHeaderSize(valid.data(), 23u, w, h), "ProbePngHeaderSize rejects truncated header");

  const auto zeroDim = MakePngHeader(13u, 0u, 256u);
  Check(!LdtkParser::ProbePngHeaderSize(zeroDim.data(), zeroDim.size(), w, h), "ProbePngHeaderSize rejects zero width");

  const auto badIhdrLen = MakePngHeader(9u, 256u, 256u);
  Check(!LdtkParser::ProbePngHeaderSize(badIhdrLen.data(), badIhdrLen.size(), w, h),
        "ProbePngHeaderSize rejects invalid IHDR chunk length != 13");

  const auto specOverflowDim = MakePngHeader(13u, 0x80000000u, 256u);
  Check(!LdtkParser::ProbePngHeaderSize(specOverflowDim.data(), specOverflowDim.size(), w, h),
        "ProbePngHeaderSize rejects width >= 2^31 per PNG spec");
}

void TestLdtkResolveTilesetAtlasMetadataValidation() {
  using namespace octarine::tilemap;
  std::cout << "[fuzz-reg] LdtkParser::ResolveTilesetAtlasMetadata non-finite/out-of-bounds guards\n";

  auto makeBaseDesc = []() {
    TilesetDesc d;
    d.assetId = "crypt";
    d.relPath = "tiles/crypt.png";
    d.textureWidth = 128.0f;
    d.textureHeight = 128.0f;
    d.tileGridSize = 16;
    return d;
  };

  // Valid packed atlas slice updates assetId, atlasSlice, and dimensions.
  {
    TilesetDesc desc = makeBaseDesc();
    const bool ok = LdtkParser::ResolveTilesetAtlasMetadata(
        desc, "tiles/crypt.png",
        [](const std::string&, const std::string&) -> std::optional<TilesetAtlasMetadata> {
          return TilesetAtlasMetadata{"crypt_packed", "__atlas_main", SDL_FRect{32.0f, 64.0f, 128.0f, 128.0f}};
        },
        [](const std::string&, const std::string&) -> std::optional<TextureDimensions> {
          return TextureDimensions{512.0f, 512.0f};
        });
    Check(ok, "ResolveTilesetAtlasMetadata applies valid atlas metadata");
    CheckEq(desc.assetId, std::string("crypt_packed"), "ResolveTilesetAtlasMetadata updates assetId");
    Check(std::abs(desc.textureWidth - 512.0f) < 0.01f && std::abs(desc.textureHeight - 512.0f) < 0.01f,
          "ResolveTilesetAtlasMetadata updates atlas texture dimensions");
    Check(std::abs(desc.atlasSlice.x - 32.0f) < 0.01f && std::abs(desc.atlasSlice.y - 64.0f) < 0.01f,
          "ResolveTilesetAtlasMetadata updates atlasSlice");
  }

  // +Inf / NaN / 0 / negative atlas dimensions must be rejected without mutating desc.
  const TextureDimensions badDims[] = {
      {std::numeric_limits<float>::infinity(), 256.0f},
      {256.0f, std::numeric_limits<float>::quiet_NaN()},
      {0.0f, 256.0f},
      {-16.0f, 256.0f},
  };
  for (const auto& dim : badDims) {
    TilesetDesc desc = makeBaseDesc();
    const bool ok = LdtkParser::ResolveTilesetAtlasMetadata(
        desc, "tiles/crypt.png",
        [](const std::string&, const std::string&) -> std::optional<TilesetAtlasMetadata> {
          return TilesetAtlasMetadata{"crypt_packed", "__atlas_main", SDL_FRect{0.0f, 0.0f, 64.0f, 64.0f}};
        },
        [dim](const std::string&, const std::string&) -> std::optional<TextureDimensions> { return dim; });
    Check(!ok, "ResolveTilesetAtlasMetadata rejects non-finite/non-positive atlas dimensions");
    Check(std::abs(desc.textureWidth - 128.0f) < 0.01f && desc.atlasSlice.w == 0.0f,
          "Rejected atlas dimensions leave TilesetDesc unmodified");
  }

  // Non-finite, non-positive, negative-origin, or out-of-bounds atlasSlice must be rejected.
  const SDL_FRect badSlices[] = {
      {std::numeric_limits<float>::quiet_NaN(), 0.0f, 64.0f, 64.0f},
      {0.0f, 0.0f, std::numeric_limits<float>::infinity(), 64.0f},
      {0.0f, 0.0f, 0.0f, 64.0f},
      {0.0f, 0.0f, -32.0f, 64.0f},
      {-1.0f, 0.0f, 64.0f, 64.0f},
      {200.0f, 0.0f, 100.0f, 64.0f},  // 200 + 100 > 256
  };
  for (const auto& badSlice : badSlices) {
    TilesetDesc desc = makeBaseDesc();
    const bool ok = LdtkParser::ResolveTilesetAtlasMetadata(
        desc, "tiles/crypt.png",
        [badSlice](const std::string&, const std::string&) -> std::optional<TilesetAtlasMetadata> {
          return TilesetAtlasMetadata{"crypt_packed", "__atlas_main", badSlice};
        },
        [](const std::string&, const std::string&) -> std::optional<TextureDimensions> {
          return TextureDimensions{256.0f, 256.0f};
        });
    Check(!ok, "ResolveTilesetAtlasMetadata rejects invalid/out-of-bounds atlasSlice");
    Check(std::abs(desc.textureWidth - 128.0f) < 0.01f && desc.atlasSlice.w == 0.0f,
          "Rejected atlasSlice leaves TilesetDesc unmodified");
  }

  // End-to-end ParseFromJsonString with synthetic non-divisible atlas dimensions & valid slice produces exact finite
  // UVs.
  const std::string json = R"JSON({
    "defaultGridSize": 16,
    "defs": {
      "tilesets": [
        { "uid": 1, "identifier": "crypt", "relPath": "tiles/crypt.png", "pxWid": 64, "pxHei": 64, "tileGridSize": 16, "padding": 2, "spacing": 3 }
      ]
    },
    "levels": [
      {
        "identifier": "L0",
        "worldX": 0,
        "worldY": 0,
        "pxWid": 32,
        "pxHei": 32,
        "layerInstances": [
          {
            "__identifier": "Props_YSort",
            "__type": "Tiles",
            "__gridSize": 16,
            "__tilesetDefUid": 1,
            "gridTiles": [{ "px": [0, 0], "src": [16, 0], "f": 1 }]
          },
          {
            "__identifier": "Ground",
            "__type": "Tiles",
            "__gridSize": 16,
            "__tilesetDefUid": 1,
            "gridTiles": [{ "px": [0, 0], "src": [0, 16], "f": 0 }]
          }
        ]
      }
    ]
  })JSON";
  const auto parsed = LdtkParser::ParseFromJsonString(
      json, "maps/", {},
      [](const std::string&, const std::string&) -> std::optional<TilesetAtlasMetadata> {
        return TilesetAtlasMetadata{"crypt", "__atlas_nondiv", SDL_FRect{17.0f, 11.0f, 64.0f, 64.0f}};
      },
      [](const std::string&, const std::string&) -> std::optional<TextureDimensions> {
        return TextureDimensions{255.0f, 127.0f};
      });
  Check(parsed.has_value() && !parsed->templates.empty(), "ParseFromJsonString succeeds with pure-CPU atlas callbacks");
  if (parsed.has_value() && !parsed->templates.empty()) {
    const auto& tmpl = parsed->templates.front();
    Check(!tmpl.staticLayers.empty() && !tmpl.ysortTiles.empty(), "Static and YSort layers populated");
    const auto& v0 = tmpl.staticLayers[0].Vertices()[0];
    const float expectedU0 = (17.0f + 0.0f + TilemapBuilder::kUvInsetPx) / 255.0f;
    const float expectedV0 = (11.0f + 16.0f + TilemapBuilder::kUvInsetPx) / 127.0f;
    Check(std::abs(v0.tex_coord.x - expectedU0) < 1e-4f && std::abs(v0.tex_coord.y - expectedV0) < 1e-4f,
          "Static tile UVs composed from non-divisible synthetic atlas slice");
    Check(std::abs(tmpl.ysortTiles[0].srcRect.x - (17.0f + 16.0f + TilemapBuilder::kUvInsetPx)) < 1e-4f,
          "YSort tile srcRect offset by synthetic atlas slice");
  }
}

void TestUserSettingsSelectTargetDisplayOverflowAndMultiMonitor() {
  using namespace octarine;
  std::cout << "[fuzz-reg] UserSettings::SelectTargetDisplay multi-monitor and INT_MAX overflow\n";

  const std::vector<DisplayBounds> multi = {
      {"LeftMonitor", {-1920, 0, 1920, 1080}, {-1920, 25, 1920, 1055}, 1.0F, false},
      {"Primary4K", {0, 0, 3840, 2160}, {0, 40, 3840, 2080}, 2.0F, true},
  };

  UserSettings byName;
  byName.displayName = "LeftMonitor";
  CheckEq(UserSettings::SelectTargetDisplay(byName, multi), 0, "SelectTargetDisplay matches monitor by name");

  UserSettings byPoint;
  byPoint.hasWindowPlacement = true;
  byPoint.windowX = -500;
  byPoint.windowY = 400;
  CheckEq(UserSettings::SelectTargetDisplay(byPoint, multi), 0,
          "SelectTargetDisplay matches negative-origin monitor by point");

  UserSettings byIndex;
  byIndex.displayIndex = 1;
  CheckEq(UserSettings::SelectTargetDisplay(byIndex, multi), 1, "SelectTargetDisplay matches monitor by index");

  const std::vector<DisplayBounds> zeroBoundsDisplay = {
      {"Zero", {0, 0, 0, 0}, {0, 0, 0, 0}, 1.0F, true},
  };
  CheckEq(UserSettings::SelectTargetDisplay(byPoint, zeroBoundsDisplay), 0,
          "SelectTargetDisplay handles non-positive display rects cleanly");

  UserSettings fallbackPrimary;
  fallbackPrimary.displayIndex = 99;
  CheckEq(UserSettings::SelectTargetDisplay(fallbackPrimary, multi), 1,
          "SelectTargetDisplay falls back to primary monitor");

  CheckEq(UserSettings::SelectTargetDisplay(fallbackPrimary, {}), -1,
          "SelectTargetDisplay returns -1 for empty display list");

  // Regression: b.x + b.w previously overflowed signed int when b.x == INT_MAX and b.w > 0.
  const std::vector<DisplayBounds> extreme = {
      {"Extreme",
       {std::numeric_limits<int>::max() - 10, std::numeric_limits<int>::max() - 10, 1920, 1080},
       {std::numeric_limits<int>::max() - 10, std::numeric_limits<int>::max() - 10, 1920, 1080},
       1.0F,
       true},
  };
  UserSettings ptSettings;
  ptSettings.hasWindowPlacement = true;
  ptSettings.windowX = std::numeric_limits<int>::max();
  ptSettings.windowY = std::numeric_limits<int>::max();
  CheckEq(UserSettings::SelectTargetDisplay(ptSettings, extreme), 0,
          "SelectTargetDisplay handles INT_MAX display bounds without signed overflow");
}

void TestUserSettingsCalculateWindowRectOverflowAndClamping() {
  using namespace octarine;
  std::cout << "[fuzz-reg] UserSettings::CalculateWindowRect negative-origin clamping and INT_MIN/INT_MAX overflow\n";

  // Negative-origin left monitor with taskbar inset.
  {
    UserSettings s;
    s.hasWindowPlacement = true;
    s.windowX = -1950;  // Within 100px tolerance of left monitor origin (-1920).
    s.windowY = 10;
    s.windowWidth = 1280;
    s.windowHeight = 720;
    const WindowRect full{-1920, 0, 1920, 1080};
    const WindowRect usable{-1920, 25, 1920, 1055};
    const WindowRect r = UserSettings::CalculateWindowRect(s, full, usable, 800, 600);
    CheckEq(r.x, -1920, "Negative-origin window X clamped to usable left edge");
    CheckEq(r.y, 25, "Negative-origin window Y clamped below taskbar");
    CheckEq(r.w, 1280, "Window width preserved when smaller than usable width");
    CheckEq(r.h, 720, "Window height preserved when smaller than usable height");
  }

  // Extreme INT_MIN / INT_MAX bounds previously caused signed integer overflow in displayBounds.x - 100,
  // displayBounds.x + displayBounds.w, usableBounds.x + max(0, usableBounds.w - 100), and centering.
  {
    UserSettings s;
    s.hasWindowPlacement = true;
    s.windowX = std::numeric_limits<int>::min();
    s.windowY = std::numeric_limits<int>::min();
    const WindowRect minBounds{std::numeric_limits<int>::min(), std::numeric_limits<int>::min(), 1920, 1080};
    const WindowRect rMin = UserSettings::CalculateWindowRect(s, minBounds, minBounds, 1280, 720);
    CheckEq(rMin.x, std::numeric_limits<int>::min(), "INT_MIN display origin handled without signed underflow");
    Check(rMin.w == 1280 && rMin.h == 720, "INT_MIN display origin preserves valid positive dimensions");

    s.windowX = std::numeric_limits<int>::max();
    s.windowY = std::numeric_limits<int>::max();
    const WindowRect maxBounds{std::numeric_limits<int>::max() - 10, std::numeric_limits<int>::max() - 10, 1920, 1080};
    const WindowRect rMax = UserSettings::CalculateWindowRect(s, maxBounds, maxBounds, 1280, 720);
    Check(rMax.w == 1280 && rMax.h == 720, "INT_MAX display bounds handled without signed overflow");
  }

  // Non-positive windowWidth/Height and non-positive defaultWidth/Height must not return negative dimensions or
  // overflow usableBounds.w - w.
  {
    UserSettings s;
    s.windowWidth = -500;
    s.windowHeight = 0;
    const WindowRect usable{0, 0, 1920, 1080};
    const WindowRect r = UserSettings::CalculateWindowRect(s, usable, usable, std::numeric_limits<int>::min(), -100);
    Check(r.w > 0 && r.h > 0, "CalculateWindowRect falls back to positive defaults when requested & default <= 0");
    Check(r.w <= usable.w && r.h <= usable.h, "Fallback dimensions stay clamped within usable bounds");
  }

  // Zero/negative display and usable bounds still return valid positive dimensions at origin.
  {
    UserSettings s;
    s.windowWidth = 900;
    s.windowHeight = 500;
    const WindowRect zeroRect{0, 0, 0, 0};
    const WindowRect r = UserSettings::CalculateWindowRect(s, zeroRect, zeroRect, 800, 600);
    Check(r.x == 0 && r.y == 0 && r.w == 900 && r.h == 500,
          "CalculateWindowRect returns positive dimensions at (0,0) when usable bounds are non-positive");
  }
}

void TestUserSettingsFullscreenTransitionAndSnapshotSanitization() {
  using namespace octarine;
  std::cout << "[fuzz-reg] UserSettings fullscreen transition planning and snapshot sanitization\n";

  // Exclusive fullscreen with NaN/Inf/negative refresh rate and non-positive default dimensions.
  {
    UserSettings s;
    s.SetWindowMode(WindowMode::ExclusiveFullscreen);
    s.fullscreenWidth = 0;
    s.fullscreenHeight = 0;
    s.windowWidth = -10;
    s.windowHeight = -10;
    s.fullscreenRefreshRate = std::numeric_limits<float>::infinity();

    const std::vector<DisplayModeSpec> modes = {
        {0, 0, 60.0F},
        {1920, 1080, std::numeric_limits<float>::quiet_NaN()},
        {1280, 720, 60.0F},
        {2560, 1440, 144.0F},
    };
    const FullscreenStatePlan plan = UserSettings::PlanFullscreenState(s, -1, 0, modes);
    Check(plan.fullscreen && plan.useExclusiveMode, "ExclusiveFullscreen plan sets fullscreen & exclusive flags");
    Check(plan.requestedMode.width > 0 && plan.requestedMode.height > 0,
          "PlanFullscreenState sanitizes non-positive dimensions");
    Check(std::isfinite(plan.requestedMode.refreshRate) && plan.requestedMode.refreshRate == 0.0F,
          "PlanFullscreenState sanitizes +Inf refresh rate to 0");
    Check(plan.matchedMode.has_value() && plan.matchedMode->width > 0 && plan.matchedMode->height > 0,
          "PlanFullscreenState selects valid closest display mode even with degenerate candidates");
  }

  // ApplyCapturedWindowSnapshot rejects +Inf/NaN/negative refresh rates and preserves finite state.
  {
    UserSettings s;
    s.fullscreenRefreshRate = std::numeric_limits<float>::quiet_NaN();
    CapturedWindowSnapshot snap;
    snap.fullscreen = true;
    snap.exclusiveFullscreenMode = DisplayModeSpec{2560, 1440, std::numeric_limits<float>::infinity()};
    s.ApplyCapturedWindowSnapshot(snap);
    Check(s.windowMode == WindowMode::ExclusiveFullscreen, "Snapshot sets ExclusiveFullscreen mode");
    CheckEq(s.fullscreenWidth, 2560, "Snapshot captures fullscreenWidth");
    CheckEq(s.fullscreenHeight, 1440, "Snapshot captures fullscreenHeight");
    Check(std::isfinite(s.fullscreenRefreshRate) && s.fullscreenRefreshRate >= 0.0F,
          "Snapshot rejects +Inf refresh rate and sanitizes pre-existing NaN");

    // Windowed snapshot with normal bounds, positive refresh, and display info.
    CapturedWindowSnapshot winSnap;
    winSnap.fullscreen = false;
    winSnap.maximized = false;
    winSnap.resizable = true;
    winSnap.displayIndex = 1;
    winSnap.displayName = "SideMonitor";
    winSnap.normalBounds = WindowRect{120, 80, 1024, 768};
    s.ApplyCapturedWindowSnapshot(winSnap);
    Check(s.windowMode == WindowMode::Windowed && s.hasWindowPlacement, "Windowed snapshot stores normal bounds");
    Check(s.windowX == 120 && s.windowY == 80 && s.windowWidth == 1024 && s.windowHeight == 768,
          "Windowed snapshot captures exact rect");
    Check(s.displayIndex == 1 && s.displayName == "SideMonitor", "Snapshot captures display index and name");

    // Borderless fullscreen snapshot (fullscreen without exclusive mode) and valid exclusive refresh rate.
    CapturedWindowSnapshot borderlessSnap;
    borderlessSnap.fullscreen = true;
    s.ApplyCapturedWindowSnapshot(borderlessSnap);
    Check(s.windowMode == WindowMode::BorderlessFullscreen, "Borderless snapshot transitions from Windowed");

    CapturedWindowSnapshot validHzSnap;
    validHzSnap.fullscreen = true;
    validHzSnap.exclusiveFullscreenMode = DisplayModeSpec{1920, 1080, 144.0F};
    s.ApplyCapturedWindowSnapshot(validHzSnap);
    Check(std::abs(s.fullscreenRefreshRate - 144.0F) < 0.01F, "Snapshot captures finite positive refresh rate");
  }

  // Borderless, Windowed, and empty-display PlanWindowApplication transitions.
  {
    const std::vector<DisplayBounds> displays = {
        {"Primary", {0, 0, 1920, 1080}, {0, 32, 1920, 1048}, 1.5F, true},
    };
    UserSettings borderless;
    borderless.SetWindowMode(WindowMode::BorderlessFullscreen);
    const auto bp = UserSettings::PlanWindowApplication(borderless, displays, 1280, 720);
    Check(bp.displayIndex == 0 && bp.fullscreenPlan.fullscreen && !bp.fullscreenPlan.useExclusiveMode,
          "PlanWindowApplication plans BorderlessFullscreen cleanly");

    const auto emptyPlan = UserSettings::PlanWindowApplication(borderless, {}, 1280, 720);
    CheckEq(emptyPlan.displayIndex, -1, "PlanWindowApplication handles empty display list cleanly");

    UserSettings windowed;
    windowed.SetWindowMode(WindowMode::Windowed);
    windowed.maximized = true;
    const auto wp = UserSettings::PlanWindowApplication(windowed, displays, 1280, 720);
    Check(wp.displayIndex == 0 && !wp.fullscreenPlan.fullscreen && wp.maximize && wp.rect.w == 1280 && wp.rect.h == 720,
          "PlanWindowApplication plans maximized Windowed restoration cleanly");
  }
}

}  // namespace

OCTARINE_TEST_SUITE(LdtkAndSettingsFuzzRegressionTest) {
  TestLdtkProbePngHeaderValidation();
  TestLdtkResolveTilesetAtlasMetadataValidation();
  TestUserSettingsSelectTargetDisplayOverflowAndMultiMonitor();
  TestUserSettingsCalculateWindowRectOverflowAndClamping();
  TestUserSettingsFullscreenTransitionAndSnapshotSanitization();
  return octarine::test::ReportSummary("LdtkAndSettingsFuzzRegressionTest");
}
