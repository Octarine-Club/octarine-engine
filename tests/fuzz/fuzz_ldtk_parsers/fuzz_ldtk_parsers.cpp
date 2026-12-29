#include <SDL3/SDL_iostream.h>
#include <fuzzer/FuzzedDataProvider.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "AssetManager/AssetManager.h"
#include "Game/GameConfig.h"
#include "Game/UserSettings.h"
#include "General/IniParser.h"
#include "General/Logger.h"
#include "Project/ProjectIni.h"
#include "Tilemap/LdtkParser.h"
#include "Tilemap/TilemapBuilder.h"
#include "Tilemap/TilemapCollision.h"
#include "Tilemap/TilemapLoader.h"
#include "Tilemap/TilemapMath.h"
#include "Tilemap/TilemapStitcher.h"
#include "UI/OssParser.h"
#include "UI/OxmlParser.h"

namespace {

constexpr size_t kMaxInputBytes = 65536;

std::filesystem::path GetTempFuzzDir() {
  static const std::filesystem::path dir = []() {
    auto p = std::filesystem::temp_directory_path() / ("octarine_fuzz_ldtk_" + std::to_string(getpid()));
    std::error_code ec;
    std::filesystem::create_directories(p, ec);
    return p;
  }();
  return dir;
}

void WriteTempFile(const std::filesystem::path& path, const std::string_view content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (out) {
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
  }
}

void ExerciseParsedTilemap(octarine::tilemap::TilemapData& data, const uint8_t flags) {
  using namespace octarine::tilemap;

  const StitchMode modes[3] = {StitchMode::Toroidal, StitchMode::ProceduralHash, StitchMode::ArenaFixed};
  const int32_t coords[5] = {-2, -1, 0, 1, 7};
  for (const StitchMode mode : modes) {
    for (const int32_t cx : coords) {
      const ChunkTemplate* tmpl = TilemapStitcher::SelectTemplate(data, mode, static_cast<uint32_t>(flags), cx, -cx);
      if (tmpl != nullptr) {
        (void)tmpl->GetCollisionLocal(0, 0);
        (void)tmpl->GetCollisionLocal(tmpl->gridWidth - 1, tmpl->gridHeight - 1);
      }
    }
  }

  if (!data.templates.empty()) {
    const ChunkTemplate& t0 = data.templates.front();
    auto getter = [&](const int32_t tx, const int32_t ty) -> uint8_t {
      const int32_t lx = GlobalTileToLocalTile(tx, std::max(1, t0.gridWidth));
      const int32_t ly = GlobalTileToLocalTile(ty, std::max(1, t0.gridHeight));
      return t0.GetCollisionLocal(lx, ly);
    };
    const int32_t ts = std::max(1, t0.tileSize);
    (void)RaycastTilemap(-8.0f, -8.0f, 80.0f, 64.0f, ts, kTileMaskGroundBlocked, getter);
    (void)ResolveCircleVsTilemap(12.0f, 12.0f, 6.0f, ts, kTileMaskGroundBlocked, getter);
    (void)ResolveAABBVsTilemap(4.0f, 4.0f, 12.0f, 12.0f, ts, kTileMaskGroundBlocked, getter);

    TilemapBuilder::RemapTemplateToAtlasSlice(data.templates.front(),
                                              data.tilesetAssets.empty() ? "" : data.tilesetAssets.front().first,
                                              SDL_FRect{16.0f, 16.0f, 128.0f, 128.0f}, 256.0f, 256.0f);
  }

  const float scale = (flags & 1u) ? 2.0f : 1.0f;
  TilemapBuilder::ApplyWorldTileScale(data, scale);
  TilemapBuilder::FinalizeTilemapData(data, (flags & 2u) != 0u);
}

void FuzzLdtkDirect(const uint8_t* data, const size_t size) {
  const std::string jsonText(reinterpret_cast<const char*>(data), size);
  // Alternate baseDir forms (empty, trailing slash, nested) to hit NormalizeDirectoryPath & ResolveRelativePath.
  const char* baseDirs[3] = {"", "maps/level/", "maps/level"};
  const std::string baseDir = baseDirs[size % 3u];
  auto parsed = octarine::tilemap::LdtkParser::ParseFromJsonString(jsonText, baseDir);
  if (parsed.has_value()) {
    ExerciseParsedTilemap(*parsed, static_cast<uint8_t>(size & 0xFFu));
  }
}

void FuzzLdtkWithOptions(const uint8_t* data, const size_t size) {
  if (size < 2) {
    return;
  }
  const uint8_t flags = data[0];
  const std::string jsonText(reinterpret_cast<const char*>(data + 1), size - 1);

  octarine::tilemap::TilemapParseOptions opts;
  opts.sliceMultiChunkLevels = (flags & 1u) != 0u;
  if ((flags & 2u) != 0u) {
    opts.collisionLayerRules.push_back({"Wall", octarine::tilemap::kTileWall});
    opts.collisionLayerRules.push_back({"Chasm", octarine::tilemap::kTileChasm});
  }
  if ((flags & 4u) != 0u) {
    opts.ysortLayerMatches = {"ysort", "props", "decor"};
  }
  if ((flags & 8u) != 0u) {
    opts.paletteMatches = {"palette", "swatch"};
  }
  opts.socketAnchorTileValue = static_cast<uint8_t>((flags >> 4u) & 0x07u);

  // Exercise TilemapLoaderRegistry format lookup, default options, variant generator, and LoadFromMemory.
  const std::string formatHint = (flags & 0x80u) ? ".ldtk" : ((flags & 0x40u) ? "LDTK" : "");
  (void)octarine::tilemap::TilemapLoaderRegistry::HasFormat(formatHint);
  (void)octarine::tilemap::TilemapLoaderRegistry::HasFormat("unknown_fmt");
  auto parsed = octarine::tilemap::TilemapLoaderRegistry::LoadFromMemory(jsonText, "worlds/sub/", formatHint, opts);
  if (parsed.has_value()) {
    octarine::tilemap::TilemapLoaderRegistry::ApplyVariantGenerator(*parsed, 2, static_cast<uint32_t>(flags));
    ExerciseParsedTilemap(*parsed, flags);
  }
}

void FuzzLdtkExternalAndRegistry(const uint8_t* data, const size_t size) {
  using namespace octarine::tilemap;

  // Register a lightweight custom memory-only loader once to cover RegisterFormat & non-WithOptions fallback.
  static const bool registered = []() {
    TilemapFormatLoader custom;
    custom.formatId = "fuzzstub";
    custom.extensions = {"fstub", ".FALT"};
    custom.loadFromMemory = [](const std::string& content, const std::string&) -> std::optional<TilemapData> {
      if (content.empty()) return std::nullopt;
      TilemapData d;
      d.templates.push_back(ChunkTemplate::CreateSolidBorder(16, 4, 4));
      return d;
    };
    TilemapLoaderRegistry::RegisterFormat(std::move(custom));
    TilemapLoaderRegistry::SetDefaultVariantGenerator([](TilemapData& data, int32_t, uint32_t) {
      if (!data.templates.empty()) {
        data.templateVariants[data.templates.front().identifier] = {data.templates.front()};
      }
    });
    return true;
  }();
  (void)registered;

  // Split payload on first NUL byte into main .ldtk and external ext.ldtkl files in temp dir.
  const std::string_view raw(reinterpret_cast<const char*>(data), size);
  const size_t sep = raw.find('\0');
  const std::string_view mainLdtk = (sep == std::string_view::npos) ? raw : raw.substr(0, sep);
  const std::string_view extLdtkl = (sep == std::string_view::npos) ? std::string_view{} : raw.substr(sep + 1);

  const std::filesystem::path dir = GetTempFuzzDir();
  const std::filesystem::path mainPath = dir / "world.ldtk";
  const std::filesystem::path extPath = dir / "ext.ldtkl";
  WriteTempFile(mainPath, mainLdtk);
  WriteTempFile(extPath, extLdtkl);

  TilemapParseOptions opts;
  opts.collisionLayerRules.push_back({"Collisions", 0});
  auto parsed = TilemapLoaderRegistry::LoadFromFile(mainPath.string(), nullptr, "", opts);
  if (parsed.has_value()) {
    ExerciseParsedTilemap(*parsed, static_cast<uint8_t>(size & 0xFFu));
  }

  // Exercise non-WithOptions custom format loader + unknown format rejection + missing file rejection.
  (void)TilemapLoaderRegistry::LoadFromMemory(std::string(mainLdtk.substr(0, std::min<size_t>(mainLdtk.size(), 64))),
                                              "", "fstub");
  (void)TilemapLoaderRegistry::LoadFromMemory("{}", "", "nonexistent_format");
  (void)LdtkParser::ParseFromFile("", nullptr);
  (void)LdtkParser::ParseFromFile((dir / "does_not_exist_12345.ldtk").string(), nullptr);

  // Exercise AssetManager-backed ParseFromFile path resolution & external level traversal guards.
  static AssetManager sAssetManager;
  static const bool sInitAssets = [&]() {
    GameConfig cfg;
    (void)cfg.LoadConfig({{"Title", "Fuzz"}, {"StartupScript", "main.lua"}, {"AssetPath", dir.string()}});
    Logger::SetLevel("off");
    Logger::SetStdoutLevel("off");
    sAssetManager.LoadGameConfig(cfg);
    CatalogEntry mapEntry;
    mapEntry.type = AssetType::Tilemap;
    mapEntry.id = "world";
    mapEntry.fullPath = mainPath.string();
    sAssetManager.GetCatalog().InsertOrReplace(std::move(mapEntry));
    return true;
  }();
  (void)sInitAssets;
  const char* lookupKeys[3] = {"world", "world.ldtk", "maps/world.ldtk"};
  (void)LdtkParser::ParseFromFile(lookupKeys[size % 3u], &sAssetManager, opts);
}

void FuzzTilemapMathCollisionBuilder(const uint8_t* data, const size_t size) {
  using namespace octarine::tilemap;
  FuzzedDataProvider fdp(data, size);

  // 1. TilemapMath
  const int32_t a = fdp.ConsumeIntegral<int32_t>();
  const int32_t b = fdp.ConsumeIntegral<int32_t>();
  const float worldX = fdp.ConsumeFloatingPoint<float>();
  const float worldY = fdp.ConsumeFloatingPoint<float>();
  const int32_t tileSize = fdp.ConsumeIntegral<int32_t>();
  const uint32_t seed = fdp.ConsumeIntegral<uint32_t>();

  (void)FloorDiv(a, b);
  (void)PositiveMod(a, b);
  (void)WorldToGlobalTile(worldX, tileSize);
  (void)WorldToChunk(worldY, tileSize);
  (void)GlobalTileToChunk(a, b);
  (void)GlobalTileToLocalTile(a, b);
  (void)PackChunkKey(a, b);
  (void)HashChunkCoord(a, b, seed);

  // 2. TilemapCollision
  const uint8_t mask = fdp.ConsumeIntegral<uint8_t>();
  const float x1 = fdp.ConsumeFloatingPoint<float>();
  const float y1 = fdp.ConsumeFloatingPoint<float>();
  const float radius = fdp.ConsumeFloatingPoint<float>();
  const float boxW = fdp.ConsumeFloatingPoint<float>();
  const float boxH = fdp.ConsumeFloatingPoint<float>();

  auto gridGetter = [seed](const int32_t tx, const int32_t ty) -> uint8_t {
    const uint64_t h = HashChunkCoord(tx, ty, seed);
    return static_cast<uint8_t>(h & 0x07u);
  };
  (void)RaycastTilemap(worldX, worldY, x1, y1, tileSize, mask, gridGetter);
  (void)ResolveCircleVsTilemap(worldX, worldY, radius, tileSize, mask, gridGetter);
  (void)ResolveAABBVsTilemap(worldX, worldY, boxW, boxH, tileSize, mask, gridGetter);

  // 3. TilemapBuilder & TilemapStitcher
  TilemapData tmData;
  tmData.tileSize = tileSize;
  tmData.chunkGridWidth = fdp.ConsumeIntegral<int32_t>();
  tmData.chunkGridHeight = fdp.ConsumeIntegral<int32_t>();

  const size_t tmplCount = fdp.ConsumeIntegralInRange<size_t>(0, 4);
  for (size_t i = 0; i < tmplCount && fdp.remaining_bytes() > 0; ++i) {
    ChunkTemplate tmpl;
    tmpl.identifier = fdp.ConsumeRandomLengthString(24);
    tmpl.gridX = fdp.ConsumeIntegral<int32_t>();
    tmpl.gridY = fdp.ConsumeIntegral<int32_t>();
    tmpl.weight = fdp.ConsumeFloatingPoint<float>();
    tmpl.isPalette = fdp.ConsumeBool();
    tmpl.edgeNorth = fdp.ConsumeRandomLengthString(12);
    tmpl.edgeEast = fdp.ConsumeRandomLengthString(12);
    tmpl.edgeSouth = fdp.ConsumeRandomLengthString(12);
    tmpl.edgeWest = fdp.ConsumeRandomLengthString(12);

    TilesetDesc ts;
    ts.assetId = "ts";
    ts.textureWidth = fdp.ConsumeFloatingPoint<float>();
    ts.textureHeight = fdp.ConsumeFloatingPoint<float>();
    ts.tileGridSize = std::max(1, fdp.ConsumeIntegralInRange<int32_t>(1, 128));
    ts.atlasSlice = SDL_FRect{fdp.ConsumeFloatingPoint<float>(), fdp.ConsumeFloatingPoint<float>(),
                              fdp.ConsumeFloatingPoint<float>(), fdp.ConsumeFloatingPoint<float>()};

    const size_t yCount = fdp.ConsumeIntegralInRange<size_t>(0, 8);
    TileLayerMesh mesh;
    mesh.tilesetAssetId = "ts";
    for (size_t q = 0; q < yCount && fdp.remaining_bytes() > 0; ++q) {
      TileQuadDesc quad;
      quad.localX = fdp.ConsumeFloatingPoint<float>();
      quad.localY = fdp.ConsumeFloatingPoint<float>();
      quad.srcX = fdp.ConsumeFloatingPoint<float>();
      quad.srcY = fdp.ConsumeFloatingPoint<float>();
      quad.size = fdp.ConsumeFloatingPoint<float>();
      quad.alpha = fdp.ConsumeFloatingPoint<float>();
      quad.flipX = fdp.ConsumeBool();
      quad.flipY = fdp.ConsumeBool();
      TilemapBuilder::AppendStaticTileQuad(mesh, ts, quad);
      TilemapBuilder::AppendYSortTile(tmpl.ysortTiles, ts, quad);
    }
    TilemapBuilder::GroupVerticalYSortTiles(tmpl.ysortTiles);
    // Exercise copy-on-write detachment & GeometryIdentity.
    TileLayerMesh cowCopy = mesh;
    (void)cowCopy.GeometryIdentity();
    (void)cowCopy.Indices();
    (void)cowCopy.MutableIndices();
    tmpl.staticLayers.push_back(std::move(mesh));
    TilemapBuilder::RemapTemplateToAtlasSlice(tmpl, "ts", ts.atlasSlice, ts.textureWidth, ts.textureHeight);
    tmData.templates.push_back(std::move(tmpl));
  }

  TilemapBuilder::FinalizeTilemapData(tmData, fdp.ConsumeBool());
  TilemapBuilder::ApplyWorldTileScale(tmData, fdp.ConsumeFloatingPoint<float>());

  const auto modeRaw = fdp.ConsumeIntegralInRange<uint8_t>(0, 3);
  (void)TilemapStitcher::SelectTemplate(tmData, static_cast<StitchMode>(modeRaw), seed, a, b);
}

void FuzzOxml(const uint8_t* data, const size_t size) {
  const std::string_view src(reinterpret_cast<const char*>(data), size);
  const OxmlParseResult res = OxmlParser::Parse(src);
  if (res.ok) {
    (void)OxmlParser::CollectStaticAssetRefs(res.document);
    for (const auto& root : res.document.roots) {
      for (const auto& [k, v] : root.attributes) {
        (void)OxmlParser::ContainsBinding(v);
        std::string expr;
        (void)OxmlParser::IsPureBinding(v, expr);
        if (k == "each") {
          (void)OxmlParser::ParseEachClause(v);
        }
      }
    }
  }
  (void)OxmlParser::ContainsBinding(src);
  std::string expr;
  (void)OxmlParser::IsPureBinding(src, expr);
  (void)OxmlParser::ParseEachClause(src);
}

void FuzzOss(const uint8_t* data, const size_t size) {
  const std::string_view src(reinterpret_cast<const char*>(data), size);
  const OssParseResult res = OssParser::Parse(src);
  if (res.ok) {
    OssStylesheet merged = res.stylesheet;
    merged.MergeFrom(res.stylesheet);
    const std::vector<std::string> classes = OssParser::SplitClassList("primary active btn");
    const auto inlineProps = OssParser::ParseInlineStyle("color: var(--fg, #fff); opacity: 0.5;");
    const OssResolvedStyle resolved = merged.Resolve("button", classes, "main_btn", inlineProps);
    (void)resolved.HasPseudoStates();
    (void)resolved.BuildStyleStateComponent();
    for (const auto& [k, v] : resolved.base) {
      octarine::Color c{};
      float f = 0.0f;
      UIUnit u = UIUnit::Px;
      float t = 0.0f;
      float r = 0.0f;
      float b = 0.0f;
      float l = 0.0f;
      (void)OssParser::ParseColor(v, c);
      (void)OssParser::ParseDimension(v, f, u);
      (void)OssParser::ParseFloat(v, f);
      (void)OssParser::ParseEdges(v, t, r, b, l);
      (void)OssParser::ParseSlice4(v, l, t, r, b);
    }
    (void)merged.ResolveVariables(src);
  }

  octarine::Color c{};
  float f = 0.0f;
  UIUnit u = UIUnit::Px;
  float a = 0.0f;
  float b = 0.0f;
  float d = 0.0f;
  float e = 0.0f;
  (void)OssParser::ParseColor(src, c);
  (void)OssParser::ParseDimension(src, f, u);
  (void)OssParser::ParseFloat(src, f);
  (void)OssParser::ParseEdges(src, a, b, d, e);
  (void)OssParser::ParseSlice4(src, a, b, d, e);
  (void)OssParser::SplitClassList(src);
  (void)OssParser::ParseInlineStyle(src);
}

void FuzzIniAndProjectIni(const uint8_t* data, const size_t size) {
  const std::string_view src(reinterpret_cast<const char*>(data), size);

  (void)octarine::IniParser::IsCommentOrBlank(src);
  std::string secOut;
  (void)octarine::IniParser::TryParseSectionHeader(src, secOut);
  std::string keyOut;
  std::string valOut;
  (void)octarine::IniParser::ParseLine(src, keyOut, valOut);

  std::vector<std::string> warnings;
  const auto entries = octarine::IniParser::ParseEntries(src, &warnings);
  (void)octarine::IniParser::ParseFlatMap(src, nullptr);

  const octarine::IniParser::Value targets[4] = {false, int64_t{0}, 0.0, std::string{}};
  for (const auto& e : entries) {
    const auto val = octarine::IniParser::ParseValue(e.value);
    (void)octarine::IniParser::FormatValue(val);
    (void)octarine::IniParser::ValueToPlainString(val);
    for (const auto& target : targets) {
      (void)octarine::IniParser::CoerceValue(val, target);
    }
    (void)octarine::IniParser::ParseBool(e.value);
    const std::string esc = octarine::IniParser::EscapeQuotedString(e.value);
    (void)octarine::IniParser::UnescapeQuotedString(esc);
  }

  (void)octarine::IniParser::UnescapeQuotedString(src);
  int64_t i64 = 0;
  double dbl = 0.0;
  (void)octarine::IniParser::TryParseInt64(src, i64);
  (void)octarine::IniParser::TryParseDouble(src, dbl);

  warnings.clear();
  const auto proj = octarine::project::ProjectIni::Parse(src, &warnings);
  (void)proj.ValidateForShipping();
}

void FuzzGameConfig(const uint8_t* data, const size_t size) {
  const std::string_view src(reinterpret_cast<const char*>(data), size);
  const auto map = octarine::IniParser::ParseFlatMap(src);

  GameConfig cfg;
  const bool loaded = cfg.LoadConfig(map);
  // Restore silent logging in case input contained LogLevel=...
  Logger::SetLevel("off");
  Logger::SetStdoutLevel("off");

  if (loaded) {
    (void)cfg.GetGameTitle();
    (void)cfg.GetStartupScript();
    (void)cfg.GetDefaultScaleMode();
    (void)cfg.GetAssetPath();
  }
  (void)cfg.HasLoadedConfig();
  (void)cfg.HasExplicitBaseResolution();
  (void)cfg.GetBaseWidth();
  (void)cfg.GetBaseHeight();
  (void)cfg.GetDefaultWidth();
  (void)cfg.GetDefaultHeight();
  (void)cfg.GetMinAspectRatio();
  (void)cfg.GetMaxAspectRatio();
  (void)cfg.GetAssetScanDirs();
  (void)cfg.GetEngineOptions();

  if (size > 0) {
    SDL_IOStream* io = SDL_IOFromConstMem(data, size);
    if (io != nullptr) {
      GameConfig streamCfg;
      (void)streamCfg.LoadConfigFromStream(io, "fuzz_config");
      Logger::SetLevel("off");
      Logger::SetStdoutLevel("off");
    }
  }
  GameConfig nullStreamCfg;
  (void)nullStreamCfg.LoadConfigFromStream(nullptr, "null_stream");
}

void FuzzUserSettings(const uint8_t* data, const size_t size) {
  const std::string_view src(reinterpret_cast<const char*>(data), size);
  octarine::UserSettings settings = octarine::UserSettings::Parse(src);
  const std::string serialized = settings.Serialize();
  auto reparsed = octarine::UserSettings::Parse(serialized);

  reparsed.DefineSetting("difficulty", int64_t{1});
  reparsed.DefineSetting("sensitivity", 1.5);
  reparsed.DefineSetting("subtitles", true);
  reparsed.DefineSetting("profile_name", std::string{"default"});
  reparsed.DefineSetting("", int64_t{0});
  (void)reparsed.SetSetting("difficulty", 2.5);
  (void)reparsed.SetSetting("difficulty", std::string{"incompatible"});
  (void)reparsed.SetSetting("", int64_t{1});
  (void)reparsed.GetSetting("difficulty");
  (void)reparsed.GetSetting("nonexistent_key");
  (void)reparsed.GetDefaultSetting("difficulty");
  (void)reparsed.GetDefaultSetting("nonexistent_key");
  (void)reparsed.HasSetting("difficulty");
  (void)reparsed.GetCustomSetting("profile_name", "fallback");
  reparsed.SetCustomSetting("custom_str", "val");
  (void)reparsed.HasCustomSetting("custom_str");

  // Exercise all built-in ResetSetting keys.
  const char* resetKeys[] = {"fullscreen",
                             "maximized",
                             "window.width",
                             "window.height",
                             "fullscreen_width",
                             "fullscreen_height",
                             "fullscreen_refresh_rate",
                             "presentation_mode",
                             "texture_scale_mode",
                             "vsync",
                             "window_resizable",
                             "ui_scale",
                             "audio.master_volume",
                             "audio_muted",
                             "fps_target",
                             "difficulty",
                             "custom_str",
                             "unknown_reset_key"};
  for (const char* k : resetKeys) {
    (void)reparsed.ResetSetting(k);
  }
  reparsed.ResetAllSettings();
  (void)reparsed.GetEffectiveWindowMode();

  // Exercise Save/Load round-trip on temp dir (with and without trailing slash) and null SDL_Window guards.
  const std::filesystem::path saveDir = GetTempFuzzDir();
  (void)reparsed.Save("");
  (void)reparsed.Load("");
  const std::string savePath = (size & 1u) ? (saveDir.string() + "/") : saveDir.string();
  if (settings.Save(savePath)) {
    octarine::UserSettings loaded;
    loaded.DefineSetting("difficulty", int64_t{1});
    (void)loaded.Load(savePath);
  }
  (void)reparsed.Load((saveDir / "nonexistent_settings_subdir").string());
  reparsed.CaptureWindow(nullptr);
  reparsed.ApplyToWindow(nullptr, 1280, 720);
}

float PickSyntheticDimension(FuzzedDataProvider& fdp) {
  switch (fdp.ConsumeIntegralInRange<uint8_t>(0, 11)) {
    case 0:
      return 0.0f;
    case 1:
      return 1.0f;
    case 2:
      return -1.0f;
    case 3:
      return -256.0f;
    case 4:
      return 13.0f;  // non-divisible
    case 5:
      return 255.0f;  // non-divisible
    case 6:
      return 256.0f;
    case 7:
      return 4096.0f;
    case 8:
      return std::numeric_limits<float>::max();
    case 9:
      return std::numeric_limits<float>::infinity();
    case 10:
      return std::numeric_limits<float>::quiet_NaN();
    default:
      return fdp.ConsumeFloatingPoint<float>();
  }
}

void FuzzLdtkAtlasAndPngProbing(const uint8_t* data, const size_t size) {
  using namespace octarine::tilemap;
  FuzzedDataProvider fdp(data, size);

  // 1. Direct PNG header probing on raw and semi-structured PNG bytes.
  float pngW = -1.0f;
  float pngH = -1.0f;
  (void)LdtkParser::ProbePngHeaderSize(nullptr, 0, pngW, pngH);
  const auto rawPngBytes = fdp.ConsumeBytes<uint8_t>(fdp.ConsumeIntegralInRange<size_t>(0, 32));
  if (LdtkParser::ProbePngHeaderSize(rawPngBytes.data(), rawPngBytes.size(), pngW, pngH)) {
    if (!std::isfinite(pngW) || !std::isfinite(pngH) || pngW <= 0.0f || pngH <= 0.0f) {
      __builtin_trap();
    }
  }

  uint8_t synthPng[24] = {0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au, 0, 0, 0, 13,
                          'I',   'H', 'D', 'R', 0,     0,     0,     0,     0, 0, 0, 0};
  if (fdp.ConsumeBool()) {
    // Optionally mutate IHDR chunk length bytes (8..11) to test header validation.
    for (int i = 8; i < 12; ++i) {
      synthPng[i] = fdp.ConsumeIntegral<uint8_t>();
    }
  }
  const uint32_t synthW = fdp.ConsumeIntegral<uint32_t>();
  const uint32_t synthH = fdp.ConsumeIntegral<uint32_t>();
  synthPng[16] = static_cast<uint8_t>((synthW >> 24u) & 0xFFu);
  synthPng[17] = static_cast<uint8_t>((synthW >> 16u) & 0xFFu);
  synthPng[18] = static_cast<uint8_t>((synthW >> 8u) & 0xFFu);
  synthPng[19] = static_cast<uint8_t>(synthW & 0xFFu);
  synthPng[20] = static_cast<uint8_t>((synthH >> 24u) & 0xFFu);
  synthPng[21] = static_cast<uint8_t>((synthH >> 16u) & 0xFFu);
  synthPng[22] = static_cast<uint8_t>((synthH >> 8u) & 0xFFu);
  synthPng[23] = static_cast<uint8_t>(synthH & 0xFFu);
  const size_t probeLen = fdp.ConsumeIntegralInRange<size_t>(0, sizeof(synthPng));
  const bool pngOk = LdtkParser::ProbePngHeaderSize(synthPng, probeLen, pngW, pngH);

  // 2. Direct ResolveTilesetAtlasMetadata with synthetic texture dimensions & slice bounds.
  const float atlasW = fdp.ConsumeBool() && pngOk ? pngW : PickSyntheticDimension(fdp);
  const float atlasH = fdp.ConsumeBool() && pngOk ? pngH : PickSyntheticDimension(fdp);
  const SDL_FRect slice{PickSyntheticDimension(fdp), PickSyntheticDimension(fdp), PickSyntheticDimension(fdp),
                        PickSyntheticDimension(fdp)};
  const bool returnMeta = fdp.ConsumeBool();
  const bool returnDims = fdp.ConsumeBool();
  const std::string resolvedId = fdp.ConsumeBool() ? "packed_tiles" : "";

  TilesetAtlasResolverFn atlasLookup = [&](const std::string&,
                                           const std::string&) -> std::optional<TilesetAtlasMetadata> {
    if (!returnMeta) return std::nullopt;
    return TilesetAtlasMetadata{resolvedId, "__atlas_synth", slice};
  };
  TilesetDimensionsLookupFn dimsLookup = [&](const std::string&,
                                             const std::string&) -> std::optional<TextureDimensions> {
    if (!returnDims) return std::nullopt;
    return TextureDimensions{atlasW, atlasH};
  };

  TilesetDesc desc;
  desc.assetId = "tileset_a";
  desc.relPath = "tiles/tileset_a.png";
  desc.textureWidth = std::max(1.0f, static_cast<float>(fdp.ConsumeIntegralInRange<int32_t>(1, 1024)));
  desc.textureHeight = std::max(1.0f, static_cast<float>(fdp.ConsumeIntegralInRange<int32_t>(1, 1024)));
  desc.tileGridSize = fdp.ConsumeIntegralInRange<int32_t>(1, 64);

  // Also test null-callback, null-AssetManager, and AssetManager-backed catalog + PNG-IO probe paths.
  (void)LdtkParser::ResolveTilesetAtlasMetadata(desc, "tiles/tileset_a.png", static_cast<const AssetManager*>(nullptr));
  (void)LdtkParser::ResolveTilesetAtlasMetadata(desc, "tiles/tileset_a.png", TilesetAtlasResolverFn{}, dimsLookup);

  {
    const std::filesystem::path pngPath = GetTempFuzzDir() / "synth_atlas.png";
    WriteTempFile(pngPath, std::string_view(reinterpret_cast<const char*>(synthPng), probeLen));

    AssetManager am;
    CatalogEntry atlasEntry;
    atlasEntry.type = AssetType::Texture;
    atlasEntry.id = "__atlas_synth";
    atlasEntry.fullPath = pngPath.string();
    am.GetCatalog().InsertOrReplace(std::move(atlasEntry));

    CatalogEntry memberEntry;
    memberEntry.type = AssetType::Texture;
    memberEntry.id = "tileset_a";
    memberEntry.fullPath = (GetTempFuzzDir() / "tileset_a.png").string();
    am.GetCatalog().InsertOrReplace(std::move(memberEntry));
    am.GetCatalog().SetAtlasMembership("tileset_a", "__atlas_synth", slice);

    TilesetDesc amDesc = desc;
    if (fdp.ConsumeBool()) {
      amDesc.assetId = "missing_id_trigger_stem_fallback";
    }
    const bool amApplied =
        fdp.ConsumeBool() ? LdtkParser::ResolveTilesetAtlasMetadata(amDesc, "tiles/tileset_a.png", &am)
                          : LdtkParser::ResolveTilesetAtlasMetadata(amDesc, "tiles/tileset_a.png", &am, dimsLookup);
    if (amApplied) {
      if (!std::isfinite(amDesc.textureWidth) || !std::isfinite(amDesc.textureHeight) || amDesc.textureWidth <= 0.0f ||
          amDesc.textureHeight <= 0.0f) {
        __builtin_trap();
      }
    }
  }

  const bool applied = LdtkParser::ResolveTilesetAtlasMetadata(desc, "tiles/tileset_a.png", atlasLookup, dimsLookup);
  if (applied) {
    if (!std::isfinite(desc.textureWidth) || !std::isfinite(desc.textureHeight) || desc.textureWidth <= 0.0f ||
        desc.textureHeight <= 0.0f) {
      __builtin_trap();
    }
    if (!std::isfinite(desc.atlasSlice.x) || !std::isfinite(desc.atlasSlice.y) || !std::isfinite(desc.atlasSlice.w) ||
        !std::isfinite(desc.atlasSlice.h) || desc.atlasSlice.w <= 0.0f || desc.atlasSlice.h <= 0.0f) {
      __builtin_trap();
    }
  }

  // 3. Full LDtk parse with synthetic atlas metadata + mismatched padding/spacing/tile sizes.
  const int32_t tileGridSize = fdp.ConsumeIntegralInRange<int32_t>(0, 64);
  const int32_t pxWid = fdp.ConsumeIntegralInRange<int32_t>(-16, 512);
  const int32_t pxHei = fdp.ConsumeIntegralInRange<int32_t>(-16, 512);
  const int32_t srcX = fdp.ConsumeIntegralInRange<int32_t>(-32, 512);
  const int32_t srcY = fdp.ConsumeIntegralInRange<int32_t>(-32, 512);
  const int32_t flipBits = fdp.ConsumeIntegralInRange<int32_t>(0, 3);
  const std::string tailJson = fdp.ConsumeRemainingBytesAsString();

  const std::string synthJson =
      (!tailJson.empty() && tailJson[0] == '{')
          ? tailJson
          : ("{\"defaultGridSize\":" + std::to_string(std::max(1, tileGridSize)) +
             ",\"defs\":{\"tilesets\":[{\"uid\":1,\"identifier\":\"tileset_a\",\"relPath\":\"tiles/tileset_a.png\","
             "\"pxWid\":" +
             std::to_string(pxWid) + ",\"pxHei\":" + std::to_string(pxHei) +
             ",\"tileGridSize\":" + std::to_string(tileGridSize) +
             ",\"padding\":2,\"spacing\":3}]},"
             "\"levels\":[{\"identifier\":\"L0\",\"worldX\":0,\"worldY\":0,\"pxWid\":64,\"pxHei\":64,"
             "\"layerInstances\":["
             "{\"__identifier\":\"Props_YSort\",\"__type\":\"Tiles\",\"__gridSize\":" +
             std::to_string(tileGridSize) + ",\"__tilesetDefUid\":1,\"gridTiles\":[{\"px\":[0,0],\"src\":[" +
             std::to_string(srcX) + "," + std::to_string(srcY) + "],\"f\":" + std::to_string(flipBits) +
             "}]},"
             "{\"__identifier\":\"Ground\",\"__type\":\"Tiles\",\"__gridSize\":" +
             std::to_string(tileGridSize) +
             ",\"__tilesetDefUid\":999,\"__tilesetRelPath\":\"fallback.png\","
             "\"gridTiles\":[{\"px\":[16,16],\"src\":[" +
             std::to_string(srcX) + "," + std::to_string(srcY) + "],\"f\":" + std::to_string(flipBits) + "}]}]}]}");

  TilemapParseOptions opts;
  opts.ysortLayerMatches = {"ysort"};
  auto parsed = LdtkParser::ParseFromJsonString(synthJson, "maps/", opts, atlasLookup, dimsLookup);
  if (parsed.has_value()) {
    for (const auto& tmpl : parsed->templates) {
      for (const auto& layer : tmpl.staticLayers) {
        for (const auto& v : layer.Vertices()) {
          if (!std::isfinite(v.tex_coord.x) || !std::isfinite(v.tex_coord.y)) {
            __builtin_trap();
          }
        }
      }
      for (const auto& yt : tmpl.ysortTiles) {
        if (!std::isfinite(yt.srcRect.x) || !std::isfinite(yt.srcRect.y) || !std::isfinite(yt.srcRect.w) ||
            !std::isfinite(yt.srcRect.h)) {
          __builtin_trap();
        }
      }
    }
    ExerciseParsedTilemap(*parsed, static_cast<uint8_t>(flipBits));
  }
}

int PickEdgeInt(FuzzedDataProvider& fdp) {
  switch (fdp.ConsumeIntegralInRange<uint8_t>(0, 10)) {
    case 0:
      return 0;
    case 1:
      return 1;
    case 2:
      return -1;
    case 3:
      return -1920;
    case 4:
      return 1920;
    case 5:
      return std::numeric_limits<int>::min();
    case 6:
      return std::numeric_limits<int>::min() + 50;
    case 7:
      return std::numeric_limits<int>::max();
    case 8:
      return std::numeric_limits<int>::max() - 50;
    case 9:
      return fdp.ConsumeIntegralInRange<int>(-4096, 4096);
    default:
      return fdp.ConsumeIntegral<int>();
  }
}

void FuzzUserSettingsWindowAndDisplays(const uint8_t* data, const size_t size) {
  using namespace octarine;
  FuzzedDataProvider fdp(data, size);

  UserSettings settings;
  settings.windowX = PickEdgeInt(fdp);
  settings.windowY = PickEdgeInt(fdp);
  settings.windowWidth = PickEdgeInt(fdp);
  settings.windowHeight = PickEdgeInt(fdp);
  settings.displayIndex = fdp.ConsumeIntegralInRange<int>(-2, 6);
  const char* dispNames[4] = {"", "Primary", "LeftMonitor", "HiDPI-4K"};
  settings.displayName = dispNames[fdp.ConsumeIntegralInRange<size_t>(0, 3)];
  settings.hasWindowPlacement = fdp.ConsumeBool();
  settings.fullscreen = fdp.ConsumeBool();
  settings.maximized = fdp.ConsumeBool();
  if (fdp.ConsumeBool()) {
    settings.windowMode = static_cast<WindowMode>(fdp.ConsumeIntegralInRange<int>(0, 2));
  }
  settings.fullscreenWidth = PickEdgeInt(fdp);
  settings.fullscreenHeight = PickEdgeInt(fdp);
  settings.fullscreenRefreshRate = PickSyntheticDimension(fdp);

  const size_t displayCount = fdp.ConsumeIntegralInRange<size_t>(0, 5);
  std::vector<DisplayBounds> displays;
  displays.reserve(displayCount);
  for (size_t i = 0; i < displayCount && fdp.remaining_bytes() > 0; ++i) {
    DisplayBounds db;
    db.name = dispNames[fdp.ConsumeIntegralInRange<size_t>(0, 3)];
    db.fullBounds = {PickEdgeInt(fdp), PickEdgeInt(fdp), PickEdgeInt(fdp), PickEdgeInt(fdp)};
    db.usableBounds = {PickEdgeInt(fdp), PickEdgeInt(fdp), PickEdgeInt(fdp), PickEdgeInt(fdp)};
    db.contentScale = PickSyntheticDimension(fdp);
    db.isPrimary = fdp.ConsumeBool();
    displays.push_back(std::move(db));
  }

  const size_t modeCount = fdp.ConsumeIntegralInRange<size_t>(0, 5);
  std::vector<DisplayModeSpec> modes;
  modes.reserve(modeCount);
  for (size_t i = 0; i < modeCount && fdp.remaining_bytes() > 0; ++i) {
    modes.push_back({PickEdgeInt(fdp), PickEdgeInt(fdp), PickSyntheticDimension(fdp)});
  }

  const int defaultW = PickEdgeInt(fdp);
  const int defaultH = PickEdgeInt(fdp);

  const int selectedIdx = UserSettings::SelectTargetDisplay(settings, displays);
  if (displays.empty() && selectedIdx != -1) {
    __builtin_trap();
  }
  if (!displays.empty() && (selectedIdx < 0 || static_cast<size_t>(selectedIdx) >= displays.size())) {
    __builtin_trap();
  }

  const WindowPlacementPlan plan = UserSettings::PlanWindowApplication(settings, displays, defaultW, defaultH, modes);
  if (plan.fullscreenPlan.useExclusiveMode) {
    if (!std::isfinite(plan.fullscreenPlan.requestedMode.refreshRate) ||
        plan.fullscreenPlan.requestedMode.refreshRate < 0.0F) {
      __builtin_trap();
    }
    if (plan.fullscreenPlan.requestedMode.width <= 0 || plan.fullscreenPlan.requestedMode.height <= 0) {
      __builtin_trap();
    }
  }
  if (plan.displayIndex >= 0 && plan.fullscreenPlan.mode == WindowMode::Windowed) {
    if (plan.rect.w <= 0 || plan.rect.h <= 0) {
      __builtin_trap();
    }
  }

  // Also test direct CalculateWindowRect and ApplyCapturedWindowSnapshot.
  const WindowRect directFull{PickEdgeInt(fdp), PickEdgeInt(fdp), PickEdgeInt(fdp), PickEdgeInt(fdp)};
  const WindowRect directUsable{PickEdgeInt(fdp), PickEdgeInt(fdp), PickEdgeInt(fdp), PickEdgeInt(fdp)};
  const WindowRect rect = UserSettings::CalculateWindowRect(settings, directFull, directUsable, defaultW, defaultH);
  if (rect.w <= 0 || rect.h <= 0) {
    __builtin_trap();
  }

  CapturedWindowSnapshot snap;
  snap.fullscreen = fdp.ConsumeBool();
  snap.maximized = fdp.ConsumeBool();
  snap.resizable = fdp.ConsumeBool();
  snap.displayIndex = fdp.ConsumeIntegralInRange<int>(-1, 4);
  snap.displayName = dispNames[fdp.ConsumeIntegralInRange<size_t>(0, 3)];
  if (fdp.ConsumeBool()) {
    snap.exclusiveFullscreenMode = DisplayModeSpec{PickEdgeInt(fdp), PickEdgeInt(fdp), PickSyntheticDimension(fdp)};
  }
  if (fdp.ConsumeBool()) {
    snap.normalBounds = WindowRect{PickEdgeInt(fdp), PickEdgeInt(fdp), PickEdgeInt(fdp), PickEdgeInt(fdp)};
  }
  settings.ApplyCapturedWindowSnapshot(snap);
  if (!std::isfinite(settings.fullscreenRefreshRate) || settings.fullscreenRefreshRate < 0.0F) {
    __builtin_trap();
  }

  const std::string ini = settings.Serialize();
  (void)UserSettings::Parse(ini);
}

}  // namespace

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/) {
  Logger::Init();
  Logger::SetLevel("off");
  Logger::SetStdoutLevel("off");
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size < 2 || size > kMaxInputBytes) {
    return 0;
  }

  const uint8_t mode = data[0] % 11u;
  const uint8_t* payload = data + 1;
  const size_t payloadSize = size - 1;

  switch (mode) {
    case 0:
      FuzzLdtkDirect(payload, payloadSize);
      break;
    case 1:
      FuzzLdtkWithOptions(payload, payloadSize);
      break;
    case 2:
      FuzzTilemapMathCollisionBuilder(payload, payloadSize);
      break;
    case 3:
      FuzzOxml(payload, payloadSize);
      break;
    case 4:
      FuzzOss(payload, payloadSize);
      break;
    case 5:
      FuzzIniAndProjectIni(payload, payloadSize);
      break;
    case 6:
      FuzzGameConfig(payload, payloadSize);
      break;
    case 7:
      FuzzUserSettings(payload, payloadSize);
      break;
    case 8:
      FuzzLdtkExternalAndRegistry(payload, payloadSize);
      break;
    case 9:
      FuzzLdtkAtlasAndPngProbing(payload, payloadSize);
      break;
    case 10:
      FuzzUserSettingsWindowAndDisplays(payload, payloadSize);
      break;
    default:
      break;
  }
  return 0;
}
