#include "Lua/Modules/TilemapModuleLuaBinding.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ECS/Registry.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/LuaSafeNumbers.h"
#include "Lua/LuaSchemaRegistry.h"
#include "Systems/TilemapSystem.h"
#include "Tilemap/ChunkTemplate.h"
#include "Tilemap/TilemapBuilder.h"

using octarine::tilemap::ChunkTemplate;
using octarine::tilemap::CollisionLayerRule;
using octarine::tilemap::kDefaultChunkGridSize;
using octarine::tilemap::kDefaultTileSize;
using octarine::tilemap::kMaxChunkArea;
using octarine::tilemap::kMaxChunkGridSize;
using octarine::tilemap::kTileChannel1;
using octarine::tilemap::kTileChannel2;
using octarine::tilemap::kTileChannel3;
using octarine::tilemap::kTileChannel4;
using octarine::tilemap::kTileChannel5;
using octarine::tilemap::kTileChannel6;
using octarine::tilemap::kTileChannel7;
using octarine::tilemap::kTileEmpty;
using octarine::tilemap::kTileMaskChannel1;
using octarine::tilemap::kTileMaskChannel2;
using octarine::tilemap::kTileMaskChannel3;
using octarine::tilemap::kTileMaskChannel4;
using octarine::tilemap::kTileMaskChannel5;
using octarine::tilemap::kTileMaskChannel6;
using octarine::tilemap::kTileMaskChannel7;
using octarine::tilemap::kTileMaskChasm;
using octarine::tilemap::kTileMaskEmpty;
using octarine::tilemap::kTileMaskGroundBlocked;
using octarine::tilemap::kTileMaskHazard;
using octarine::tilemap::kTileMaskProjectileBlocked;
using octarine::tilemap::kTileMaskSolid;
using octarine::tilemap::kTileMaskSurface;
using octarine::tilemap::kTileMaskWall;
using octarine::tilemap::kTileSurface;
using octarine::tilemap::kTileWall;
using octarine::tilemap::PropSpawnDesc;
using octarine::tilemap::StitchMode;
using octarine::tilemap::TileLayerMesh;
using octarine::tilemap::TilemapBuilder;
using octarine::tilemap::TilemapData;
using octarine::tilemap::TilemapLoadOptions;
using octarine::tilemap::TileQuadDesc;
using octarine::tilemap::TilesetDesc;

namespace {

using octarine::lua_safe::ReadIntegralOr;
using octarine::lua_safe::ReadOptIntegral;
using octarine::lua_safe::SafeInt;

constexpr float kMaxSafeWorldCoord = 1.0e7F;

[[nodiscard]] bool IsSafeWorldCoord(const float v) noexcept {
  return std::isfinite(v) && std::abs(v) <= kMaxSafeWorldCoord;
}

TilemapSystem* EnsureTilemap(Registry* r) {
  if (r == nullptr) {
    return nullptr;
  }
  if (auto* tm = r->TryGet<TilemapSystem>()) {
    return tm;
  }
  return &r->Set<TilemapSystem>(TilemapSystem());
}

StitchMode ParseStitchMode(const std::string& modeStr) {
  if (modeStr == "procedural_hash" || modeStr == "ProceduralHash" || modeStr == "procedural") {
    return StitchMode::ProceduralHash;
  }
  if (modeStr == "arena_fixed" || modeStr == "ArenaFixed" || modeStr == "arena") {
    return StitchMode::ArenaFixed;
  }
  return StitchMode::Toroidal;
}

const char* StitchModeToString(const StitchMode mode) {
  switch (mode) {
    case StitchMode::ProceduralHash:
      return "procedural_hash";
    case StitchMode::ArenaFixed:
      return "arena_fixed";
    case StitchMode::Toroidal:
    default:
      return "toroidal";
  }
}

std::string GetStringOr(const sol::table& t, const char* key, std::string fallback = {}) {
  if (const auto opt = t.get<sol::optional<std::string>>(key); opt.has_value()) {
    return *opt;
  }
  return fallback;
}

void ParseLuaCollisionLayerRules(const sol::table& t, std::vector<CollisionLayerRule>& outRules) {
  const sol::optional<sol::table> rulesOpt = t.get<sol::optional<sol::table>>("collision_layers");
  if (!rulesOpt.has_value()) {
    return;
  }
  for (const auto& [_, val] : *rulesOpt) {
    if (val.is<std::string>()) {
      outRules.push_back(CollisionLayerRule{val.as<std::string>(), 0});
    } else if (val.is<sol::table>()) {
      const sol::table ruleTbl = val.as<sol::table>();
      const std::string match = GetStringOr(ruleTbl, "match", GetStringOr(ruleTbl, "name", ""));
      if (!match.empty()) {
        const uint8_t overrideVal = static_cast<uint8_t>(std::clamp(ReadIntegralOr<int>(ruleTbl, "value", 0), 0, 255));
        outRules.push_back(CollisionLayerRule{match, overrideVal});
      }
    }
  }
}

void ParseLuaStringListOption(const sol::table& t, const char* key, std::vector<std::string>& outList) {
  const sol::optional<sol::table> listOpt = t.get<sol::optional<sol::table>>(key);
  if (!listOpt.has_value()) {
    return;
  }
  for (const auto& [_, val] : *listOpt) {
    if (val.is<std::string>()) {
      const std::string s = val.as<std::string>();
      if (!s.empty()) {
        outList.push_back(s);
      }
    }
  }
}

TilemapLoadOptions ParseLoadOptions(const sol::optional<sol::table>& opts) {
  TilemapLoadOptions parsed;
  if (!opts.has_value()) {
    return parsed;
  }
  const sol::table& t = *opts;
  if (const sol::optional<std::string> modeStr = t.get<sol::optional<std::string>>("stitch_mode");
      modeStr.has_value()) {
    parsed.stitchMode = ParseStitchMode(*modeStr);
  }
  parsed.seed = ReadIntegralOr<uint32_t>(t, "seed", parsed.seed);
  parsed.loadRadius = ReadIntegralOr<int32_t>(t, "load_radius", parsed.loadRadius);
  parsed.unloadRadius = ReadIntegralOr<int32_t>(t, "unload_radius", parsed.unloadRadius);
  parsed.ysortLayer = ReadIntegralOr<unsigned int>(t, "ysort_layer", parsed.ysortLayer);
  parsed.tileScale = t.get_or("tile_scale", parsed.tileScale);
  parsed.variantCount = ReadIntegralOr<int32_t>(t, "variant_count", parsed.variantCount);
  parsed.formatHint = GetStringOr(t, "format", parsed.formatHint);

  ParseLuaCollisionLayerRules(t, parsed.parseOptions.collisionLayerRules);
  ParseLuaStringListOption(t, "ysort_layers", parsed.parseOptions.ysortLayerMatches);
  ParseLuaStringListOption(t, "palette_names", parsed.parseOptions.paletteMatches);

  if (const auto anchorOpt = ReadOptIntegral<uint8_t>(t, "socket_anchor_tile"); anchorOpt.has_value()) {
    parsed.parseOptions.socketAnchorTileValue = *anchorOpt;
  }
  if (const auto sliceOpt = t.get<sol::optional<bool>>("slice_multi_chunk"); sliceOpt.has_value()) {
    parsed.parseOptions.sliceMultiChunkLevels = *sliceOpt;
  }
  if (const auto solidOpt = ReadOptIntegral<uint8_t>(t, "solid_mask"); solidOpt.has_value()) {
    parsed.defaultSolidMask = *solidOpt;
  }
  if (const auto raycastOpt = ReadOptIntegral<uint8_t>(t, "raycast_mask"); raycastOpt.has_value()) {
    parsed.defaultRaycastMask = *raycastOpt;
  }
  return parsed;
}

using TilesetMap = std::unordered_map<std::string, TilesetDesc>;

TilesetMap ParseLuaTilesets(const sol::table& dataTable, const int32_t defaultTileSize, TilemapData& outData) {
  TilesetMap map;
  const sol::optional<sol::table> listOpt = dataTable.get<sol::optional<sol::table>>("tilesets");
  if (!listOpt.has_value()) {
    return map;
  }
  for (const auto& [_, val] : *listOpt) {
    if (!val.is<sol::table>()) continue;
    const sol::table tsTable = val.as<sol::table>();
    TilesetDesc desc;
    desc.assetId = GetStringOr(tsTable, "id", "");
    desc.relPath = GetStringOr(tsTable, "file", GetStringOr(tsTable, "rel_path", ""));
    desc.textureWidth = std::max(1.0f, tsTable.get_or("width", 256.0f));
    desc.textureHeight = std::max(1.0f, tsTable.get_or("height", 256.0f));
    desc.tileGridSize = std::max(1, ReadIntegralOr<int32_t>(tsTable, "tile_size", defaultTileSize));
    if (!desc.assetId.empty()) {
      outData.tilesetAssets.emplace_back(desc.assetId, desc.relPath);
      map[desc.assetId] = std::move(desc);
    }
  }
  return map;
}

TilesetDesc ResolveLuaTileset(const std::string& id, const TilesetMap& tilesets, const int32_t defaultTileSize) {
  if (const auto it = tilesets.find(id); it != tilesets.end()) {
    return it->second;
  }
  if (!tilesets.empty()) {
    return tilesets.begin()->second;
  }
  TilesetDesc fallback;
  fallback.assetId = id.empty() ? "default_tileset" : id;
  fallback.tileGridSize = defaultTileSize;
  return fallback;
}

TileQuadDesc ParseLuaTileQuad(const sol::table& tileTable, const float gridSize) {
  TileQuadDesc quad;
  quad.size = gridSize;
  if (const auto gx = ReadOptIntegral<int32_t>(tileTable, "gx"); gx.has_value()) {
    quad.localX = static_cast<float>(*gx) * gridSize;
    quad.localY = static_cast<float>(ReadIntegralOr<int32_t>(tileTable, "gy", 0)) * gridSize;
  } else {
    quad.localX = tileTable.get_or("x", 0.0f);
    quad.localY = tileTable.get_or("y", 0.0f);
  }
  quad.srcX = tileTable.get_or("src_x", 0.0f);
  quad.srcY = tileTable.get_or("src_y", 0.0f);
  quad.alpha = tileTable.get_or("alpha", 1.0f);
  quad.flipX = tileTable.get_or("flip_x", false);
  quad.flipY = tileTable.get_or("flip_y", false);
  return quad;
}

void ParseLuaStaticLayer(const sol::table& layerTable, const TilesetMap& tilesets, const int32_t defaultTileSize,
                         ChunkTemplate& outTmpl) {
  const std::string tsId = GetStringOr(layerTable, "tileset", "");
  const TilesetDesc ts = ResolveLuaTileset(tsId, tilesets, defaultTileSize);
  const auto gridSize =
      static_cast<float>(std::max(1, ReadIntegralOr<int32_t>(layerTable, "tile_size", ts.tileGridSize)));

  TileLayerMesh mesh;
  mesh.layerName = GetStringOr(layerTable, "name", "Ground");
  mesh.tilesetAssetId = ts.assetId;
  mesh.tilesetRelPath = ts.relPath;
  mesh.renderLayer = ReadIntegralOr<uint32_t>(layerTable, "render_layer", 0u);
  mesh.renderDepth = layerTable.get_or("render_depth", static_cast<float>(outTmpl.staticLayers.size()));

  if (const auto tilesOpt = layerTable.get<sol::optional<sol::table>>("tiles"); tilesOpt.has_value()) {
    TilemapBuilder::ReserveLayerMesh(mesh, tilesOpt->size());
    for (const auto& [_, tileVal] : *tilesOpt) {
      if (tileVal.is<sol::table>()) {
        const TileQuadDesc quad = ParseLuaTileQuad(tileVal.as<sol::table>(), gridSize);
        TilemapBuilder::AppendStaticTileQuad(mesh, ts, quad);
      }
    }
  }
  if (!mesh.Vertices().empty()) {
    outTmpl.staticLayers.push_back(std::move(mesh));
  }
}

void ParseLuaYSortTiles(const sol::table& tmplTable, const TilesetMap& tilesets, const int32_t defaultTileSize,
                        ChunkTemplate& outTmpl) {
  const auto ysortOpt = tmplTable.get<sol::optional<sol::table>>("ysort_tiles");
  if (!ysortOpt.has_value()) {
    return;
  }
  for (const auto& [_, tileVal] : *ysortOpt) {
    if (!tileVal.is<sol::table>()) continue;
    const sol::table tileTable = tileVal.as<sol::table>();
    const std::string tsId = GetStringOr(tileTable, "tileset", "");
    const TilesetDesc ts = ResolveLuaTileset(tsId, tilesets, defaultTileSize);
    const auto gridSize =
        static_cast<float>(std::max(1, ReadIntegralOr<int32_t>(tileTable, "tile_size", ts.tileGridSize)));
    const TileQuadDesc quad = ParseLuaTileQuad(tileTable, gridSize);
    TilemapBuilder::AppendYSortTile(outTmpl.ysortTiles, ts, quad);
  }
  TilemapBuilder::GroupVerticalYSortTiles(outTmpl.ysortTiles);
}

void ParseLuaCollisions(const sol::table& tmplTable, ChunkTemplate& outTmpl) {
  const auto collOpt = tmplTable.get<sol::optional<sol::table>>("collisions");
  if (!collOpt.has_value()) {
    return;
  }
  const size_t maxCells = std::min(static_cast<size_t>(outTmpl.gridWidth * outTmpl.gridHeight), kMaxChunkArea);
  const size_t len = std::min(collOpt->size(), maxCells);
  for (size_t i = 0; i < len; ++i) {
    const int val = ReadIntegralOr<int>(*collOpt, static_cast<int>(i + 1), 0);
    outTmpl.collisions[i] = static_cast<uint8_t>(std::clamp(val, 0, 255));
  }
}

void ParseLuaFieldMap(const sol::table& fieldsTable,
                      std::unordered_map<std::string, octarine::tilemap::PropFieldVal>& outFields) {
  for (const auto& [k, v] : fieldsTable) {
    if (!k.is<std::string>()) continue;
    const std::string key = k.as<std::string>();
    if (v.is<bool>()) {
      outFields[key] = v.as<bool>();
    } else if (v.is<std::string>()) {
      outFields[key] = v.as<std::string>();
    } else if (v.is<double>()) {
      const double d = v.as<double>();
      constexpr double kMinI64 = -9223372036854775808.0;
      constexpr double kMaxI64Exclusive = 9223372036854775808.0;
      if (std::isfinite(d) && std::floor(d) == d && d >= kMinI64 && d < kMaxI64Exclusive) {
        outFields[key] = static_cast<int64_t>(d);
      } else {
        outFields[key] = d;
      }
    }
  }
}

void ParseLuaProps(const sol::table& tmplTable, const int32_t defaultTileSize, ChunkTemplate& outTmpl) {
  const auto propsOpt = tmplTable.get<sol::optional<sol::table>>("props");
  if (!propsOpt.has_value()) {
    return;
  }
  for (const auto& [_, propVal] : *propsOpt) {
    if (!propVal.is<sol::table>()) continue;
    const sol::table propTable = propVal.as<sol::table>();
    PropSpawnDesc desc;
    desc.identifier = GetStringOr(propTable, "id", "Prop");
    desc.localX = propTable.get_or("x", 0.0f);
    desc.localY = propTable.get_or("y", 0.0f);
    desc.width = propTable.get_or("width", static_cast<float>(defaultTileSize));
    desc.height = propTable.get_or("height", static_cast<float>(defaultTileSize));
    desc.propIndex = static_cast<uint32_t>(outTmpl.propSpawns.size());
    if (const auto fieldsOpt = propTable.get<sol::optional<sol::table>>("fields"); fieldsOpt.has_value()) {
      ParseLuaFieldMap(*fieldsOpt, desc.fields);
    }
    outTmpl.propSpawns.push_back(std::move(desc));
  }
}

ChunkTemplate ParseLuaTemplate(const sol::table& tmplTable, const TilesetMap& tilesets, const TilemapData& data) {
  ChunkTemplate tmpl;
  tmpl.identifier = GetStringOr(tmplTable, "id", "Chunk");
  tmpl.gridX = ReadIntegralOr<int32_t>(tmplTable, "grid_x", 0);
  tmpl.gridY = ReadIntegralOr<int32_t>(tmplTable, "grid_y", 0);
  tmpl.tileSize = data.tileSize;
  tmpl.gridWidth =
      std::clamp(ReadIntegralOr<int32_t>(tmplTable, "grid_width", data.chunkGridWidth), 1, kMaxChunkGridSize);
  tmpl.gridHeight =
      std::clamp(ReadIntegralOr<int32_t>(tmplTable, "grid_height", data.chunkGridHeight), 1, kMaxChunkGridSize);
  tmpl.weight = std::max(0.0f, tmplTable.get_or("weight", 1.0f));
  tmpl.isBorder = tmplTable.get_or("is_border", false);
  tmpl.biome = GetStringOr(tmplTable, "biome", "");
  tmpl.edgeNorth = GetStringOr(tmplTable, "edge_north", "");
  tmpl.edgeEast = GetStringOr(tmplTable, "edge_east", "");
  tmpl.edgeSouth = GetStringOr(tmplTable, "edge_south", "");
  tmpl.edgeWest = GetStringOr(tmplTable, "edge_west", "");
  if (const auto fieldsOpt = tmplTable.get<sol::optional<sol::table>>("fields"); fieldsOpt.has_value()) {
    ParseLuaFieldMap(*fieldsOpt, tmpl.fields);
  }

  ParseLuaCollisions(tmplTable, tmpl);
  if (const auto layersOpt = tmplTable.get<sol::optional<sol::table>>("static_layers"); layersOpt.has_value()) {
    for (const auto& [_, layerVal] : *layersOpt) {
      if (layerVal.is<sol::table>()) {
        ParseLuaStaticLayer(layerVal.as<sol::table>(), tilesets, data.tileSize, tmpl);
      }
    }
  }
  ParseLuaYSortTiles(tmplTable, tilesets, data.tileSize, tmpl);
  ParseLuaProps(tmplTable, data.tileSize, tmpl);
  return tmpl;
}

bool AppendParsedLuaTemplate(ChunkTemplate tmpl, const bool hasExplicitW, const bool hasExplicitH, TilemapData& data) {
  if (tmpl.isBorder) {
    data.borderTemplate = std::move(tmpl);
    return true;
  }
  if (TilemapBuilder::IsPaletteTemplateName(tmpl.identifier)) {
    data.paletteTemplates.push_back(std::move(tmpl));
    return false;
  }
  if (!hasExplicitW) data.chunkGridWidth = tmpl.gridWidth;
  if (!hasExplicitH) data.chunkGridHeight = tmpl.gridHeight;
  data.templates.push_back(std::move(tmpl));
  return false;
}

std::optional<TilemapData> BuildTilemapDataFromLuaTable(const sol::table& dataTable) {
  TilemapData data;
  data.sourceFormat = GetStringOr(dataTable, "source_format", "lua_data");
  data.tileSize = std::clamp(ReadIntegralOr<int32_t>(dataTable, "tile_size", kDefaultTileSize), 1, 4096);
  const auto explicitGridW = ReadOptIntegral<int32_t>(dataTable, "chunk_grid_width");
  const auto explicitGridH = ReadOptIntegral<int32_t>(dataTable, "chunk_grid_height");
  data.chunkGridWidth = std::clamp(explicitGridW.value_or(kDefaultChunkGridSize), 1, kMaxChunkGridSize);
  data.chunkGridHeight = std::clamp(explicitGridH.value_or(kDefaultChunkGridSize), 1, kMaxChunkGridSize);

  const TilesetMap tilesets = ParseLuaTilesets(dataTable, data.tileSize, data);
  const auto tmplsOpt = dataTable.get<sol::optional<sol::table>>("templates");
  if (!tmplsOpt.has_value()) {
    return std::nullopt;
  }

  bool foundExplicitBorder = false;
  for (const auto& [_, tmplVal] : *tmplsOpt) {
    if (!tmplVal.is<sol::table>()) continue;
    ChunkTemplate tmpl = ParseLuaTemplate(tmplVal.as<sol::table>(), tilesets, data);
    if (AppendParsedLuaTemplate(std::move(tmpl), explicitGridW.has_value(), explicitGridH.has_value(), data)) {
      foundExplicitBorder = true;
    }
  }

  if (data.templates.empty() && !foundExplicitBorder) {
    return std::nullopt;
  }
  if (data.templates.empty() && foundExplicitBorder) {
    data.templates.push_back(data.borderTemplate);
  }
  TilemapBuilder::FinalizeTilemapData(data, foundExplicitBorder);
  return data;
}

void BindLoadFunctions(sol::table& tm, LuaBindingContext& ctx) {
  using octarine::lua_schema::LuaSchemaRegistry;
  LuaSchemaRegistry::SetFunction(tm, "tilemap", "load",
                                 [&ctx](const std::string& path, const sol::optional<sol::table>& opts) -> bool {
                                   Registry* r = ctx.GetRegistry();
                                   auto* sys = EnsureTilemap(r);
                                   return (sys != nullptr) && sys->Load(*r, path, ParseLoadOptions(opts));
                                 });

  LuaSchemaRegistry::SetFunction(
      tm, "tilemap", "load_json", [&ctx](const std::string& jsonText, const sol::optional<sol::table>& opts) -> bool {
        Registry* r = ctx.GetRegistry();
        auto* sys = EnsureTilemap(r);
        return (sys != nullptr) && sys->LoadFromJsonString(*r, jsonText, ParseLoadOptions(opts));
      });

  LuaSchemaRegistry::SetFunction(
      tm, "tilemap", "load_data", [&ctx](const sol::table& dataTable, const sol::optional<sol::table>& opts) -> bool {
        Registry* r = ctx.GetRegistry();
        auto* sys = EnsureTilemap(r);
        if (sys == nullptr) {
          return false;
        }
        auto built = BuildTilemapDataFromLuaTable(dataTable);
        if (!built.has_value()) {
          return false;
        }
        return sys->LoadFromData(*r, std::move(*built), ParseLoadOptions(opts), "<lua_data>");
      });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "unload", [&ctx]() {
    Registry* r = ctx.GetRegistry();
    if (auto* sys = EnsureTilemap(r)) sys->Unload(*r);
  });
}

void BindReloadFunctions(sol::table& tm, LuaBindingContext& ctx) {
  using octarine::lua_schema::LuaSchemaRegistry;
  LuaSchemaRegistry::SetFunction(tm, "tilemap", "reload", [&ctx]() -> bool {
    Registry* r = ctx.GetRegistry();
    auto* sys = EnsureTilemap(r);
    return (sys != nullptr) && sys->Reload(*r);
  });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "is_loaded", [&ctx]() -> bool {
    const auto* sys = EnsureTilemap(ctx.GetRegistry());
    return (sys != nullptr) && sys->IsLoaded();
  });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "on_reload", [&ctx](const sol::object& fnObj) {
    auto* sys = EnsureTilemap(ctx.GetRegistry());
    if (sys == nullptr) return;
    if (fnObj.is<sol::protected_function>()) {
      sys->SetOnReload(fnObj.as<sol::protected_function>());
    } else {
      sys->ClearOnReload();
    }
  });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "get_revision", [&ctx]() -> uint64_t {
    const auto* sys = EnsureTilemap(ctx.GetRegistry());
    return sys != nullptr ? sys->GetMapRevision() : 0u;
  });
}

void ApplyStitchModeFromLua(LuaBindingContext& ctx, const std::string& modeStr,
                            const sol::optional<SafeInt<uint32_t>>& seedOpt) {
  Registry* r = ctx.GetRegistry();
  auto* sys = EnsureTilemap(r);
  if (sys == nullptr) return;
  const uint32_t seed = seedOpt.has_value() ? seedOpt->value : sys->GetSeed();
  sys->SetStitchMode(*r, ParseStitchMode(modeStr), seed);
}

void BindStitchFunctions(sol::table& tm, LuaBindingContext& ctx) {
  using octarine::lua_schema::LuaSchemaRegistry;
  LuaSchemaRegistry::SetFunction(
      tm, "tilemap", "set_stitch_mode",
      [&ctx](const std::string& modeStr, const sol::optional<SafeInt<uint32_t>>& seedOpt) -> void {
        ApplyStitchModeFromLua(ctx, modeStr, seedOpt);
      });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "get_stitch_mode", [&ctx]() -> std::string {
    const auto* sys = EnsureTilemap(ctx.GetRegistry());
    return StitchModeToString(sys != nullptr ? sys->GetStitchMode() : StitchMode::Toroidal);
  });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "get_seed", [&ctx]() -> uint32_t {
    const auto* sys = EnsureTilemap(ctx.GetRegistry());
    return sys != nullptr ? sys->GetSeed() : 0u;
  });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "set_window_radii",
                                 [&ctx](const int32_t loadRadius, const int32_t unloadRadius) {
                                   if (auto* sys = EnsureTilemap(ctx.GetRegistry())) {
                                     sys->SetWindowRadii(loadRadius, unloadRadius);
                                   }
                                 });

  LuaSchemaRegistry::SetFunction(
      tm, "tilemap", "set_chunk_override",
      [&ctx](const int32_t chunkX, const int32_t chunkY, const sol::optional<std::string>& tmplIdOpt) -> bool {
        Registry* r = ctx.GetRegistry();
        auto* sys = EnsureTilemap(r);
        return (sys != nullptr) && sys->SetChunkOverride(*r, chunkX, chunkY, tmplIdOpt.value_or(std::string{}));
      });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "clear_chunk_overrides", [&ctx]() {
    Registry* r = ctx.GetRegistry();
    if (auto* sys = EnsureTilemap(r)) {
      sys->ClearChunkOverrides(*r);
    }
  });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "get_chunk_template_id",
                                 [&ctx](const int32_t chunkX, const int32_t chunkY) -> std::string {
                                   const auto* sys = EnsureTilemap(ctx.GetRegistry());
                                   return sys != nullptr ? sys->GetChunkTemplateId(chunkX, chunkY) : std::string{};
                                 });
}

void BindMaterialFunctions(sol::table& tm, LuaBindingContext& ctx) {
  using octarine::lua_schema::LuaSchemaRegistry;
  LuaSchemaRegistry::SetFunction(tm, "tilemap", "set_ysort_material", [&ctx](const int materialId) {
    if (auto* sys = EnsureTilemap(ctx.GetRegistry())) {
      sys->SetYSortMaterial(static_cast<std::uint8_t>(std::clamp(materialId, 0, 255)));
    }
  });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "get_ysort_material", [&ctx]() -> int {
    const auto* sys = EnsureTilemap(ctx.GetRegistry());
    return sys != nullptr ? static_cast<int>(sys->GetYSortMaterial()) : 0;
  });

  LuaSchemaRegistry::SetFunction(
      tm, "tilemap", "set_layer_material", [&ctx](const std::string& layerName, const int materialId) -> bool {
        auto* sys = EnsureTilemap(ctx.GetRegistry());
        return sys != nullptr &&
               sys->SetStaticLayerMaterial(layerName, static_cast<std::uint8_t>(std::clamp(materialId, 0, 255)));
      });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "get_layer_material", [&ctx](const std::string& layerName) -> int {
    const auto* sys = EnsureTilemap(ctx.GetRegistry());
    return sys != nullptr ? static_cast<int>(sys->GetStaticLayerMaterial(layerName)) : 0;
  });
}

void BindPropFunctions(sol::table& tm, LuaBindingContext& ctx) {
  using octarine::lua_schema::LuaSchemaRegistry;
  LuaSchemaRegistry::SetFunction(tm, "tilemap", "set_prop_spawner", [&ctx](const sol::object& fnObj) {
    auto* sys = EnsureTilemap(ctx.GetRegistry());
    if (sys == nullptr) return;
    if (fnObj.is<sol::protected_function>()) {
      sys->SetPropSpawner(fnObj.as<sol::protected_function>());
    } else {
      sys->ClearPropSpawner();
    }
  });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "mark_prop_consumed",
                                 [&ctx](const int32_t cx, const int32_t cy, const uint32_t propIdx) {
                                   if (auto* sys = EnsureTilemap(ctx.GetRegistry())) {
                                     sys->MarkPropConsumed(cx, cy, propIdx);
                                   }
                                 });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "is_prop_consumed",
                                 [&ctx](const int32_t cx, const int32_t cy, const uint32_t propIdx) -> bool {
                                   const auto* sys = EnsureTilemap(ctx.GetRegistry());
                                   return (sys != nullptr) && sys->IsPropConsumed(cx, cy, propIdx);
                                 });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "clear_consumed_props", [&ctx]() {
    if (auto* sys = EnsureTilemap(ctx.GetRegistry())) {
      sys->ClearConsumedProps();
    }
  });
}

sol::table BuildTemplatesLuaList(sol::state_view lua, const TilemapSystem* sys) {
  sol::table list = lua.create_table();
  if (sys == nullptr || !sys->IsLoaded()) {
    return list;
  }
  const auto& templates = sys->GetTilemapData().templates;
  for (size_t i = 0; i < templates.size(); ++i) {
    const auto& tmpl = templates[i];
    sol::table entry = lua.create_table();
    entry.set("id", tmpl.identifier);
    entry.set("biome", tmpl.biome);
    entry.set("weight", tmpl.weight);
    entry.set("edge_north", tmpl.edgeNorth);
    entry.set("edge_east", tmpl.edgeEast);
    entry.set("edge_south", tmpl.edgeSouth);
    entry.set("edge_west", tmpl.edgeWest);
    sol::table fieldsTbl = lua.create_table();
    for (const auto& [k, v] : tmpl.fields) {
      std::visit([&](const auto& val) { fieldsTbl.set(k, sol::make_object(lua, val)); }, v);
    }
    entry.set("fields", fieldsTbl);
    sol::table propsTbl = lua.create_table();
    for (size_t p = 0; p < tmpl.propSpawns.size(); ++p) {
      const auto& prop = tmpl.propSpawns[p];
      sol::table pt = lua.create_table();
      pt.set("id", prop.identifier);
      pt.set("x", prop.localX);
      pt.set("y", prop.localY);
      pt.set("width", prop.width);
      pt.set("height", prop.height);
      pt.set("pivot_x", prop.pivotX);
      pt.set("pivot_y", prop.pivotY);
      pt.set("index", prop.propIndex);
      sol::table propFieldsTbl = lua.create_table();
      for (const auto& [fk, fv] : prop.fields) {
        std::visit([&](const auto& val) { propFieldsTbl.set(fk, sol::make_object(lua, val)); }, fv);
      }
      pt.set("fields", propFieldsTbl);
      propsTbl.set(p + 1, pt);
    }
    entry.set("props", propsTbl);
    list.set(i + 1, entry);
  }
  return list;
}

void BindInspectionFunctions(sol::table& tm, LuaBindingContext& ctx) {
  using octarine::lua_schema::LuaSchemaRegistry;
  LuaSchemaRegistry::SetFunction(tm, "tilemap", "get_active_chunk_count", [&ctx]() -> size_t {
    const auto* sys = EnsureTilemap(ctx.GetRegistry());
    return sys != nullptr ? sys->GetActiveChunkCount() : 0u;
  });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "get_camera_chunk", [&ctx]() -> std::tuple<int32_t, int32_t> {
    const auto* sys = EnsureTilemap(ctx.GetRegistry());
    if (sys == nullptr) return {0, 0};
    return {sys->GetCameraChunkX(), sys->GetCameraChunkY()};
  });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "get_chunk_size",
                                 [&ctx]() -> std::tuple<int32_t, int32_t, int32_t, int32_t, int32_t> {
                                   const auto* sys = EnsureTilemap(ctx.GetRegistry());
                                   if (sys == nullptr) return {0, 0, 0, 0, 0};
                                   return {sys->GetChunkPixelWidth(), sys->GetChunkPixelHeight(),
                                           sys->GetChunkGridWidth(), sys->GetChunkGridHeight(), sys->GetTileSize()};
                                 });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "get_templates", [&ctx](sol::this_state s) -> sol::table {
    return BuildTemplatesLuaList(sol::state_view(s), EnsureTilemap(ctx.GetRegistry()));
  });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "set_debug_overlay",
                                 [&ctx](const bool showBounds, const bool showCollisions) {
                                   if (auto* sys = EnsureTilemap(ctx.GetRegistry())) {
                                     sys->SetShowChunkBounds(showBounds);
                                     sys->SetShowCollisionOverlay(showCollisions);
                                   }
                                 });
}

[[nodiscard]] bool AreSafeWorldCoords(const float a, const float b) noexcept {
  return IsSafeWorldCoord(a) && IsSafeWorldCoord(b);
}

[[nodiscard]] uint8_t ResolveOptionalMask(const sol::optional<SafeInt<uint8_t>>& maskOpt,
                                          const uint8_t fallback) noexcept {
  return maskOpt.has_value() ? maskOpt->value : fallback;
}

std::tuple<bool, float, float, float, float, float, int> QueryTilemapRaycast(
    const LuaBindingContext& ctx, const float x0, const float y0, const float x1, const float y1,
    const sol::optional<SafeInt<uint8_t>>& maskOpt) {
  const auto* sys = EnsureTilemap(ctx.GetRegistry());
  if (sys == nullptr || !AreSafeWorldCoords(x0, y0) || !AreSafeWorldCoords(x1, y1)) {
    return {false, x1, y1, 0.0f, 0.0f, 0.0f, 0};
  }
  const auto hit = sys->Raycast(x0, y0, x1, y1, ResolveOptionalMask(maskOpt, sys->GetDefaultRaycastMask()));
  return {hit.hit, hit.hitX, hit.hitY, hit.normalX, hit.normalY, hit.distance, static_cast<int>(hit.tileValue)};
}

std::tuple<float, float> ResolveTilemapCircle(const LuaBindingContext& ctx, const float wx, const float wy,
                                              const float radius, const sol::optional<SafeInt<uint8_t>>& maskOpt) {
  const auto* sys = EnsureTilemap(ctx.GetRegistry());
  if (sys == nullptr || !AreSafeWorldCoords(wx, wy) || !IsSafeWorldCoord(radius)) {
    return {wx, wy};
  }
  const glm::vec2 res = sys->ResolveCircle(wx, wy, radius, ResolveOptionalMask(maskOpt, sys->GetDefaultSolidMask()));
  return {res.x, res.y};
}

std::tuple<float, float> ResolveTilemapAABB(const LuaBindingContext& ctx, const float wx, const float wy, const float w,
                                            const float h, const sol::optional<SafeInt<uint8_t>>& maskOpt) {
  const auto* sys = EnsureTilemap(ctx.GetRegistry());
  if (sys == nullptr || !AreSafeWorldCoords(wx, wy) || !AreSafeWorldCoords(w, h)) {
    return {wx, wy};
  }
  const glm::vec2 res = sys->ResolveAABB(wx, wy, w, h, ResolveOptionalMask(maskOpt, sys->GetDefaultSolidMask()));
  return {res.x, res.y};
}

[[nodiscard]] bool QueryTilemapPaddedSolidAt(const LuaBindingContext& ctx, const float wx, const float wy,
                                             const float pad, const sol::optional<SafeInt<uint8_t>>& maskOpt) {
  const auto* sys = EnsureTilemap(ctx.GetRegistry());
  if (sys == nullptr || !sys->IsLoaded() || !AreSafeWorldCoords(wx, wy) || !IsSafeWorldCoord(pad)) {
    return false;
  }
  const uint8_t mask = ResolveOptionalMask(maskOpt, sys->GetDefaultSolidMask());
  if (sys->IsSolidAt(wx, wy, mask)) {
    return true;
  }
  if (pad <= 0.0f) {
    return false;
  }
  const float posX = wx + pad;
  const float negX = wx - pad;
  const float posY = wy + pad;
  const float negY = wy - pad;
  return (IsSafeWorldCoord(posX) && sys->IsSolidAt(posX, wy, mask)) ||
         (IsSafeWorldCoord(negX) && sys->IsSolidAt(negX, wy, mask)) ||
         (IsSafeWorldCoord(posY) && sys->IsSolidAt(wx, posY, mask)) ||
         (IsSafeWorldCoord(negY) && sys->IsSolidAt(wx, negY, mask));
}

void BindCollisionQueryFunctions(sol::table& tm, LuaBindingContext& ctx) {
  using octarine::lua_schema::LuaSchemaRegistry;
  LuaSchemaRegistry::SetFunction(tm, "tilemap", "get_tile_at", [&ctx](const float wx, const float wy) -> int {
    const auto* sys = EnsureTilemap(ctx.GetRegistry());
    if (sys == nullptr || !AreSafeWorldCoords(wx, wy)) {
      return static_cast<int>(kTileEmpty);
    }
    return static_cast<int>(sys->GetTileAt(wx, wy));
  });

  LuaSchemaRegistry::SetFunction(
      tm, "tilemap", "is_solid_at",
      [&ctx](const float wx, const float wy, const sol::optional<SafeInt<uint8_t>>& maskOpt) -> bool {
        const auto* sys = EnsureTilemap(ctx.GetRegistry());
        if (sys == nullptr || !AreSafeWorldCoords(wx, wy)) return false;
        return sys->IsSolidAt(wx, wy, ResolveOptionalMask(maskOpt, sys->GetDefaultSolidMask()));
      });

  LuaSchemaRegistry::SetFunction(
      tm, "tilemap", "is_padded_solid_at",
      [&ctx](const float wx, const float wy, const float pad, const sol::optional<SafeInt<uint8_t>>& maskOpt) -> bool {
        return QueryTilemapPaddedSolidAt(ctx, wx, wy, pad, maskOpt);
      },
      {"wx", "wy", "pad", "mask"});

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "raycast",
                                 [&ctx](const float x0, const float y0, const float x1, const float y1,
                                        const sol::optional<SafeInt<uint8_t>>& maskOpt) {
                                   return QueryTilemapRaycast(ctx, x0, y0, x1, y1, maskOpt);
                                 });

  LuaSchemaRegistry::SetFunction(
      tm, "tilemap", "resolve_circle",
      [&ctx](const float wx, const float wy, const float radius, const sol::optional<SafeInt<uint8_t>>& maskOpt) {
        return ResolveTilemapCircle(ctx, wx, wy, radius, maskOpt);
      });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "resolve_aabb",
                                 [&ctx](const float wx, const float wy, const float w, const float h,
                                        const sol::optional<SafeInt<uint8_t>>& maskOpt) {
                                   return ResolveTilemapAABB(ctx, wx, wy, w, h, maskOpt);
                                 });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "set_default_masks",
                                 [&ctx](const uint8_t solidMask, const uint8_t raycastMask) {
                                   if (auto* sys = EnsureTilemap(ctx.GetRegistry())) {
                                     sys->SetDefaultMasks(solidMask, raycastMask);
                                   }
                                 });

  LuaSchemaRegistry::SetFunction(tm, "tilemap", "get_default_masks", [&ctx]() -> std::tuple<uint8_t, uint8_t> {
    const auto* sys = EnsureTilemap(ctx.GetRegistry());
    if (sys == nullptr) {
      return {octarine::tilemap::kTileMaskGroundBlocked, octarine::tilemap::kTileMaskProjectileBlocked};
    }
    return {sys->GetDefaultSolidMask(), sys->GetDefaultRaycastMask()};
  });
}

}  // namespace

void LuaModuleBinding<TilemapModule>::install(sol::state& lua, LuaBindingContext& ctx) {
  sol::table tm = lua.create_table();

  tm.set("TILE_EMPTY", static_cast<int>(octarine::tilemap::kTileEmpty));
  tm.set("TILE_1", static_cast<int>(kTileChannel1));
  tm.set("TILE_2", static_cast<int>(kTileChannel2));
  tm.set("TILE_3", static_cast<int>(kTileChannel3));
  tm.set("TILE_4", static_cast<int>(kTileChannel4));
  tm.set("TILE_5", static_cast<int>(kTileChannel5));
  tm.set("TILE_6", static_cast<int>(kTileChannel6));
  tm.set("TILE_7", static_cast<int>(kTileChannel7));

  tm.set("TILE_SOLID", static_cast<int>(octarine::tilemap::kTileSolid));
  tm.set("TILE_CHASM", static_cast<int>(octarine::tilemap::kTileChasm));
  tm.set("TILE_HAZARD", static_cast<int>(octarine::tilemap::kTileHazard));
  tm.set("TILE_SURFACE", static_cast<int>(kTileSurface));
  tm.set("TILE_WALL", static_cast<int>(kTileWall));

  tm.set("MASK_EMPTY", static_cast<int>(kTileMaskEmpty));
  tm.set("MASK_1", static_cast<int>(kTileMaskChannel1));
  tm.set("MASK_2", static_cast<int>(kTileMaskChannel2));
  tm.set("MASK_3", static_cast<int>(kTileMaskChannel3));
  tm.set("MASK_4", static_cast<int>(kTileMaskChannel4));
  tm.set("MASK_5", static_cast<int>(kTileMaskChannel5));
  tm.set("MASK_6", static_cast<int>(kTileMaskChannel6));
  tm.set("MASK_7", static_cast<int>(kTileMaskChannel7));

  tm.set("MASK_SOLID", static_cast<int>(kTileMaskSolid));
  tm.set("MASK_CHASM", static_cast<int>(kTileMaskChasm));
  tm.set("MASK_HAZARD", static_cast<int>(kTileMaskHazard));
  tm.set("MASK_SURFACE", static_cast<int>(kTileMaskSurface));
  tm.set("MASK_WALL", static_cast<int>(kTileMaskWall));
  tm.set("MASK_GROUND_BLOCKED", static_cast<int>(kTileMaskGroundBlocked));
  tm.set("MASK_PROJECTILE_BLOCKED", static_cast<int>(kTileMaskProjectileBlocked));

  BindLoadFunctions(tm, ctx);
  BindReloadFunctions(tm, ctx);
  BindStitchFunctions(tm, ctx);
  BindMaterialFunctions(tm, ctx);
  BindPropFunctions(tm, ctx);
  BindInspectionFunctions(tm, ctx);
  BindCollisionQueryFunctions(tm, ctx);

  EnsureTilemap(ctx.GetRegistry());
  lua["tilemap"] = tm;
}
