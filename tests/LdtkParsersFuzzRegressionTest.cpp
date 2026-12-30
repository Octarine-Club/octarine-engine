#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "Game/GameConfig.h"
#include "Game/UserSettings.h"
#include "General/IniParser.h"
#include "Project/ProjectIni.h"
#include "TestHarness.h"
#include "Tilemap/LdtkParser.h"
#include "Tilemap/TilemapBuilder.h"
#include "Tilemap/TilemapCollision.h"
#include "Tilemap/TilemapLoader.h"
#include "Tilemap/TilemapMath.h"
#include "Tilemap/TilemapStitcher.h"
#include "UI/OssParser.h"
#include "UI/OxmlParser.h"

using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

void TestTilemapMathOverflowAndNonFinite() {
  using namespace octarine::tilemap;
  std::cout << "[fuzz-reg] TilemapMath INT32_MIN / non-finite / out-of-range casts\n";

  // PositiveMod with b == INT32_MIN previously triggered UBSan negate-overflow on -b.
  const int32_t modMin = PositiveMod(-1, std::numeric_limits<int32_t>::min());
  CheckEq(modMin, std::numeric_limits<int32_t>::max(), "PositiveMod(-1, INT32_MIN) == INT32_MAX without UB");
  CheckEq(PositiveMod(std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::min()), 0,
          "PositiveMod(INT32_MIN, INT32_MIN) == 0");

  // FloorDiv with INT32_MIN / -1 previously triggered signed division overflow.
  const int32_t divOverflow = FloorDiv(std::numeric_limits<int32_t>::min(), -1);
  CheckEq(divOverflow, std::numeric_limits<int32_t>::max(), "FloorDiv(INT32_MIN, -1) saturates to INT32_MAX");

  // WorldToGlobalTile and WorldToChunk with huge floats, NaN, and Inf previously triggered float-cast-overflow UB.
  CheckEq(WorldToGlobalTile(5.97258e29f, 1), std::numeric_limits<int32_t>::max(),
          "WorldToGlobalTile(5.97e29f, 1) clamps to INT32_MAX");
  CheckEq(WorldToGlobalTile(-5.97258e29f, 1), std::numeric_limits<int32_t>::min(),
          "WorldToGlobalTile(-5.97e29f, 1) clamps to INT32_MIN");
  CheckEq(WorldToGlobalTile(std::numeric_limits<float>::quiet_NaN(), 16), 0, "WorldToGlobalTile(NaN, 16) returns 0");
  CheckEq(WorldToGlobalTile(std::numeric_limits<float>::infinity(), 16), 0, "WorldToGlobalTile(Inf, 16) returns 0");

  CheckEq(WorldToChunk(5.97258e29f, 1), std::numeric_limits<int32_t>::max(),
          "WorldToChunk(5.97e29f, 1) clamps to INT32_MAX");
  CheckEq(WorldToChunk(std::numeric_limits<float>::quiet_NaN(), 16), 0, "WorldToChunk(NaN, 16) returns 0");
}

void TestTilemapCollisionExtremeBoundsAndOverflow() {
  using namespace octarine::tilemap;
  std::cout << "[fuzz-reg] TilemapCollision extreme radius / INT32_MAX / non-finite\n";

  auto alwaysSolid = [](int32_t, int32_t) -> uint8_t { return kTileSolid; };

  // Huge coordinates / radius previously caused INT32_MAX + 1 signed overflow and infinite timeout loop.
  const glm::vec2 c1 = ResolveCircleVsTilemap(5.97258e29f, 0.0f, 1e20f, 1, kTileMaskSolid, alwaysSolid);
  Check(std::isfinite(c1.x) && std::isfinite(c1.y), "ResolveCircleVsTilemap with huge coords/radius terminates safely");

  const glm::vec2 c2 =
      ResolveCircleVsTilemap(std::numeric_limits<float>::quiet_NaN(), 0.0f, 8.0f, 16, kTileMaskSolid, alwaysSolid);
  Check(std::isnan(c2.x), "ResolveCircleVsTilemap returns immediately on NaN input");

  const glm::vec2 b1 = ResolveAABBVsTilemap(5.97258e29f, 0.0f, 1e20f, 1e20f, 1, kTileMaskSolid, alwaysSolid);
  Check(std::isfinite(b1.x) && std::isfinite(b1.y), "ResolveAABBVsTilemap with huge box terminates safely");

  const TileRaycastHit r1 = RaycastTilemap(5.97258e29f, 0.0f, -5.97258e29f, 0.0f, 1, kTileMaskSolid,
                                           [](int32_t, int32_t) -> uint8_t { return kTileEmpty; });
  Check(!r1.hit, "RaycastTilemap with huge span avoids signed overflow and Inf distance");

  const TileRaycastHit r2 =
      RaycastTilemap(std::numeric_limits<float>::quiet_NaN(), 0.0f, 10.0f, 10.0f, 16, kTileMaskSolid, alwaysSolid);
  Check(!r2.hit, "RaycastTilemap rejects NaN input cleanly");

  // ChunkTileQueryCache must handle INT32_MIN/INT32_MAX global tiles and non-positive chunk grids without UB.
  ChunkTemplate solidTmpl;
  solidTmpl.gridWidth = 3;
  solidTmpl.gridHeight = 3;
  solidTmpl.collisions.fill(kTileSolid);
  ChunkTileQueryCache extremeCache(3, 3, [&](int32_t, int32_t) noexcept { return &solidTmpl; });
  CheckEq(extremeCache(std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::min()), kTileSolid,
          "ChunkTileQueryCache handles INT32_MIN without int64 overflow");
  CheckEq(extremeCache(std::numeric_limits<int32_t>::min() + 1, std::numeric_limits<int32_t>::min()), kTileSolid,
          "ChunkTileQueryCache fast-path handles INT32_MIN + 1 without overflow");
  CheckEq(extremeCache(std::numeric_limits<int32_t>::max(), std::numeric_limits<int32_t>::max()), kTileSolid,
          "ChunkTileQueryCache handles INT32_MAX without int64 overflow");
  ChunkTileQueryCache zeroGridCache(0, 0, [&](int32_t, int32_t) noexcept { return &solidTmpl; });
  CheckEq(zeroGridCache(0, 0), kTileEmpty, "ChunkTileQueryCache rejects non-positive chunkGridWidth safely");
}

void TestTilemapBuilderAndStitcherOverflow() {
  using namespace octarine::tilemap;
  std::cout << "[fuzz-reg] TilemapBuilder RecomputeGridBounds + TilemapStitcher SelectToroidal overflow\n";

  // TilemapBuilder::RecomputeGridBounds previously overflowed maxGridX + 1 when gridX == INT32_MAX.
  TilemapData data;
  ChunkTemplate t0;
  t0.identifier = "Extreme";
  t0.gridX = std::numeric_limits<int32_t>::max();
  t0.gridY = std::numeric_limits<int32_t>::max();
  data.templates.push_back(t0);
  TilemapBuilder::RecomputeGridBounds(data);
  CheckEq(data.gridCols, std::numeric_limits<int32_t>::max(), "RecomputeGridBounds clamps gridCols at INT32_MAX");
  CheckEq(data.gridRows, std::numeric_limits<int32_t>::max(), "RecomputeGridBounds clamps gridRows at INT32_MAX");

  // TilemapStitcher::SelectToroidal previously overflowed wrappedY * cols + wrappedX.
  TilemapData stitchData;
  ChunkTemplate s0;
  s0.identifier = "A";
  s0.gridX = 0;
  s0.gridY = 0;
  stitchData.templates.push_back(s0);
  stitchData.gridCols = 1827466477;
  stitchData.gridRows = 1827466477;
  const ChunkTemplate* picked =
      TilemapStitcher::SelectTemplate(stitchData, StitchMode::Toroidal, 0u, 1511809121, 1511809121);
  Check(picked != nullptr, "SelectToroidal handles huge gridCols * wrappedY without signed overflow");
}

void TestIniParserCoerceOverflowAndOssNaN() {
  std::cout << "[fuzz-reg] IniParser::CoerceValue double->int64 overflow + OssParser NaN float-cast-overflow\n";

  // IniParser::CoerceValue previously cast out-of-range double directly to int64_t (UBSan float-cast-overflow).
  const auto c1 =
      octarine::IniParser::CoerceValue(octarine::IniParser::Value{-9.22337e23}, octarine::IniParser::Value{int64_t{0}});
  Check(!c1.has_value(), "IniParser::CoerceValue rejects out-of-range negative double -> int64_t");

  const auto c2 = octarine::IniParser::CoerceValue(octarine::IniParser::Value{9223372036854775808.0},
                                                   octarine::IniParser::Value{int64_t{0}});
  Check(!c2.has_value(), "IniParser::CoerceValue rejects 2^63 double -> int64_t boundary");

  const auto c3 = octarine::IniParser::CoerceValue(octarine::IniParser::Value{std::numeric_limits<double>::quiet_NaN()},
                                                   octarine::IniParser::Value{int64_t{0}});
  Check(!c3.has_value(), "IniParser::CoerceValue rejects NaN double -> int64_t");

  const auto c4 =
      octarine::IniParser::CoerceValue(octarine::IniParser::Value{42.0}, octarine::IniParser::Value{int64_t{0}});
  Check(c4.has_value() && std::get<int64_t>(*c4) == 42, "IniParser::CoerceValue still coerces valid double -> int64_t");

  // OssParser::ParseFloat previously accepted NaN/Inf, causing UBSan float-cast-overflow in BuildStyleStateComponent
  // and ParseColor.
  float parsedFloat = 0.0f;
  Check(!OssParser::ParseFloat("NaN", parsedFloat), "OssParser::ParseFloat rejects NaN");
  Check(!OssParser::ParseFloat("Infinity", parsedFloat), "OssParser::ParseFloat rejects Infinity");
  octarine::Color parsedColor{};
  Check(!OssParser::ParseColor("rgba(NaN, 0, 0, NaN)", parsedColor), "OssParser::ParseColor rejects NaN channels");

  const auto ossRes =
      OssParser::Parse("button:hover { border-width: NaN; opacity: NaN; background-color: rgb(NaN,0,0); }");
  Check(ossRes.ok, "OSS rule with NaN property parses structurally");
  const auto resolved = ossRes.stylesheet.Resolve("button", {}, "");
  const auto stateComp = resolved.BuildStyleStateComponent();
  Check(!stateComp.hover.HasBorderWidth(), "NaN border-width ignored without UB");
  Check(!stateComp.hover.HasOpacity(), "NaN opacity ignored without UB");
}

void TestOxmlDeepNestingRejectedCleanly() {
  std::cout << "[fuzz-reg] OxmlParser deep nesting depth guard (stack-overflow prevention)\n";

  // Unbounded recursion previously caused ASan stack-overflow on deeply nested opening tags.
  std::string deepOxml;
  deepOxml.reserve(std::size_t{18000} * 3);
  for (int i = 0; i < 18000; ++i) {
    deepOxml += "<a>";
  }
  const OxmlParseResult res = OxmlParser::Parse(deepOxml);
  Check(!res.ok, "OxmlParser rejects 18000-deep unclosed element tree without stack overflow");
  Check(!res.error.empty(), "OxmlParser records descriptive error for exceeded depth");

  // Legitimate moderate nesting still parses cleanly.
  std::string validNested;
  for (int i = 0; i < 32; ++i) validNested += "<v>";
  for (int i = 0; i < 32; ++i) validNested += "</v>";
  const OxmlParseResult okRes = OxmlParser::Parse(validNested);
  Check(okRes.ok, "OxmlParser still accepts 32-deep valid element tree");
}

void TestLdtkExtremeNumbersAndSliceBomb() {
  using namespace octarine::tilemap;
  std::cout << "[fuzz-reg] LdtkParser extreme int32/float overflows and multi-chunk slice OOM bomb\n";

  // Huge defaultGridSize, INT32_MIN..INT32_MAX worldX span, and 1e308 floats previously triggered UBSan
  // signed-integer-overflow (LdtkParser.cpp:612, 872, 900, 906) and float-cast-overflow (SafeFloat/TryReadFloatPair).
  const std::string extremeJson = R"JSON({
    "defaultGridSize": 2147483647,
    "defs": {
      "tilesets": [
        { "uid": 1, "identifier": "Big", "relPath": "t.png", "pxWid": 2147483647, "pxHei": -5, "tileGridSize": 2147483647 }
      ]
    },
    "levels": [
      {
        "identifier": "L0",
        "worldX": -2147483648,
        "worldY": -2147483648,
        "pxWid": 16,
        "pxHei": 16,
        "fieldInstances": [
          { "__identifier": "weight", "__value": 1e308 },
          { "__identifier": "bigu", "__value": 18446744073709551615 }
        ],
        "layerInstances": [
          {
            "__identifier": "Collisions",
            "__type": "IntGrid",
            "__cWid": 2,
            "__cHei": 2,
            "intGridCsv": [18446744073709551615, -9223372036854775808, 1, 2]
          },
          {
            "__identifier": "Ground",
            "__type": "Tiles",
            "__opacity": 1e308,
            "gridTiles": [{ "px": [0, 0], "src": [0, 0], "a": 1e308 }]
          },
          {
            "__identifier": "Entities",
            "__type": "Entities",
            "entityInstances": [{ "__identifier": "E", "px": [0, 0], "__pivot": [1e308, -1e308] }]
          }
        ]
      },
      {
        "identifier": "L1",
        "worldX": 2147483647,
        "worldY": 2147483647,
        "pxWid": 64,
        "pxHei": 64,
        "layerInstances": []
      }
    ]
  })JSON";
  const auto extremeOpt = LdtkParser::ParseFromJsonString(extremeJson);
  Check(extremeOpt.has_value(), "LdtkParser handles extreme int32/uint64/1e308 values without UB");

  // Tiny 192-byte JSON pairing a 1x1-tile level with a 512x512-tile level previously caused >1 GB OOM abort
  // by slicing 512*512 = 262,144 ChunkTemplates (4 KB collisions array each).
  const std::string sliceBombJson = R"JSON({
    "defaultGridSize": 16,
    "levels": [
      { "identifier": "A", "worldX": 0, "worldY": 0, "pxWid": 16, "pxHei": 16, "layerInstances": [] },
      { "identifier": "B", "worldX": 16, "worldY": 0, "pxWid": 8192, "pxHei": 8192, "layerInstances": [] }
    ]
  })JSON";
  const auto bombOpt = LdtkParser::ParseFromJsonString(sliceBombJson);
  Check(!bombOpt.has_value(), "LdtkParser rejects multi-chunk slice OOM bomb cleanly with nullopt");
}

void TestGameConfigAndUserSettingsNonFiniteRejected() {
  std::cout << "[fuzz-reg] GameConfig and UserSettings reject NaN/Inf floats\n";

  GameConfig cfg;
  const auto cfgMap = octarine::IniParser::ParseFlatMap(
      "Title=App\nStartupScript=main.lua\nMinAspectRatio=NaN\nMaxAspectRatio=Inf\nHotReloadPollSeconds=NaN\n");
  Check(cfg.LoadConfig(cfgMap), "GameConfig loads valid keys while ignoring non-finite float overrides");
  Check(std::isfinite(cfg.GetMinAspectRatio()), "GameConfig MinAspectRatio remains finite");
  Check(std::isfinite(cfg.GetMaxAspectRatio()), "GameConfig MaxAspectRatio remains finite");
  Check(std::isfinite(cfg.GetEngineOptions().hotReloadPollSeconds), "GameConfig hotReloadPollSeconds remains finite");

  const auto us = octarine::UserSettings::Parse(
      "[window]\nfullscreen_refresh_rate=Inf\nui_scale=NaN\n[audio]\nmaster_volume=NaN\n");
  Check(std::isfinite(us.fullscreenRefreshRate), "UserSettings fullscreenRefreshRate remains finite");
  Check(std::isfinite(us.uiScale), "UserSettings uiScale remains finite");
  Check(std::isfinite(us.masterVolume), "UserSettings masterVolume remains finite");
}

}  // namespace

OCTARINE_TEST_SUITE(LdtkParsersFuzzRegressionTest) {
  TestTilemapMathOverflowAndNonFinite();
  TestTilemapCollisionExtremeBoundsAndOverflow();
  TestTilemapBuilderAndStitcherOverflow();
  TestIniParserCoerceOverflowAndOssNaN();
  TestOxmlDeepNestingRejectedCleanly();
  TestLdtkExtremeNumbersAndSliceBomb();
  TestGameConfigAndUserSettingsNonFiniteRejected();
  return octarine::test::ReportSummary("LdtkParsersFuzzRegressionTest");
}
