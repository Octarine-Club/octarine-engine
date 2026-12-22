#include "Tilemap/LdtkParser.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <limits>
#include <nlohmann/json.hpp>
#include <unordered_map>

#include "AssetManager/AssetManager.h"
#include "AssetManager/SdlFileReader.h"
#include "General/Logger.h"
#include "Tilemap/TilemapBuilder.h"
#include "Tilemap/TilemapLoader.h"
#include "Tilemap/TilemapMath.h"

namespace octarine::tilemap {

namespace {

using Json = nlohmann::json;

struct TilesetDef {
  int32_t uid = 0;
  TilesetDesc desc{};
};

struct LevelRawCoord {
  int32_t worldX = 0;
  int32_t worldY = 0;
  int32_t pxWid = kDefaultChunkGridSize * kDefaultTileSize;
  int32_t pxHei = kDefaultChunkGridSize * kDefaultTileSize;
};

struct ParsedLevelRaw {
  ChunkTemplate tmpl{};
  LevelRawCoord coord{};
  int32_t rawGridW = kDefaultChunkGridSize;
  int32_t rawGridH = kDefaultChunkGridSize;
  std::vector<uint8_t> rawCollisions{};
};

std::filesystem::path NormalizeDirectoryPath(const std::string& raw) {
  std::filesystem::path p = std::filesystem::path(raw).lexically_normal();
  while (p.filename().empty() && p.has_parent_path() && p != p.root_path()) {
    p = p.parent_path();
  }
  return p;
}

bool HasAbsoluteOrRootPath(const std::string& raw) {
  if (raw.empty()) return false;
  const std::filesystem::path p(raw);
  return p.is_absolute() || p.has_root_name() || p.has_root_directory();
}

bool HasEscapingTraversal(const std::filesystem::path& p) {
  if (p.empty()) return true;
  const auto norm = p.lexically_normal();
  return norm.empty() || *norm.begin() == "..";
}

std::string SafeString(const Json& obj, const char* key, const std::string& def = {}) {
  if (!obj.is_object()) return def;
  const auto it = obj.find(key);
  return (it != obj.end() && it->is_string()) ? it->get<std::string>() : def;
}

int32_t SafeInt(const Json& obj, const char* key, const int32_t def = 0) {
  if (!obj.is_object()) return def;
  const auto it = obj.find(key);
  if (it == obj.end()) return def;
  if (it->is_number_integer()) {
    return static_cast<int32_t>(std::clamp<int64_t>(it->get<int64_t>(), std::numeric_limits<int32_t>::min(),
                                                    std::numeric_limits<int32_t>::max()));
  }
  if (it->is_number_float()) {
    const double v = it->get<double>();
    if (!std::isfinite(v)) return def;
    return static_cast<int32_t>(std::clamp(v, static_cast<double>(std::numeric_limits<int32_t>::min()),
                                           static_cast<double>(std::numeric_limits<int32_t>::max())));
  }
  return def;
}

float SafeFloat(const Json& obj, const char* key, const float def = 0.0f) {
  if (!obj.is_object()) return def;
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_number()) return def;
  const double v = it->get<double>();
  return std::isfinite(v) ? static_cast<float>(v) : def;
}

bool TryReadIntPair(const Json& obj, const char* key, int32_t& outX, int32_t& outY) {
  if (!obj.is_object()) return false;
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_array() || it->size() < 2) return false;
  if (!(*it)[0].is_number() || !(*it)[1].is_number()) return false;
  const double vx = (*it)[0].get<double>();
  const double vy = (*it)[1].get<double>();
  if (!std::isfinite(vx) || !std::isfinite(vy)) return false;
  outX = static_cast<int32_t>(std::clamp(vx, static_cast<double>(std::numeric_limits<int32_t>::min()),
                                         static_cast<double>(std::numeric_limits<int32_t>::max())));
  outY = static_cast<int32_t>(std::clamp(vy, static_cast<double>(std::numeric_limits<int32_t>::min()),
                                         static_cast<double>(std::numeric_limits<int32_t>::max())));
  return true;
}

bool TryReadFloatPair(const Json& obj, const char* key, float& outX, float& outY) {
  if (!obj.is_object()) return false;
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_array() || it->size() < 2) return false;
  if (!(*it)[0].is_number() || !(*it)[1].is_number()) return false;
  const double vx = (*it)[0].get<double>();
  const double vy = (*it)[1].get<double>();
  if (!std::isfinite(vx) || !std::isfinite(vy)) return false;
  outX = static_cast<float>(vx);
  outY = static_cast<float>(vy);
  return true;
}

std::string ResolveRelativePath(const std::string& baseDir, const std::string& relPath) {
  if (relPath.empty()) {
    return {};
  }
  std::string normalizedRel = relPath;
  std::replace(normalizedRel.begin(), normalizedRel.end(), '\\', '/');
  if (HasAbsoluteOrRootPath(normalizedRel)) {
    return {};
  }
  if (baseDir.empty()) {
    return std::filesystem::path(normalizedRel).lexically_normal().generic_string();
  }
  return (NormalizeDirectoryPath(baseDir) / normalizedRel).lexically_normal().generic_string();
}

bool ProbePngHeaderSize(SDL_IOStream* io, float& outWidth, float& outHeight) {
  if (io == nullptr) return false;
  unsigned char hdr[24]{};
  const size_t got = SDL_ReadIO(io, hdr, sizeof(hdr));
  SDL_CloseIO(io);
  constexpr unsigned char kPngSig[8] = {0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au};
  if (got < sizeof(hdr) || !std::equal(std::begin(kPngSig), std::end(kPngSig), std::begin(hdr)) || hdr[12] != 'I' ||
      hdr[13] != 'H' || hdr[14] != 'D' || hdr[15] != 'R') {
    return false;
  }
  const uint32_t w = (static_cast<uint32_t>(hdr[16]) << 24u) | (static_cast<uint32_t>(hdr[17]) << 16u) |
                     (static_cast<uint32_t>(hdr[18]) << 8u) | static_cast<uint32_t>(hdr[19]);
  const uint32_t h = (static_cast<uint32_t>(hdr[20]) << 24u) | (static_cast<uint32_t>(hdr[21]) << 16u) |
                     (static_cast<uint32_t>(hdr[22]) << 8u) | static_cast<uint32_t>(hdr[23]);
  if (w == 0u || h == 0u) return false;
  outWidth = static_cast<float>(w);
  outHeight = static_cast<float>(h);
  return true;
}

void ResolveTilesetAtlasMetadata(TilesetDesc& desc, const std::string& rawRel, const AssetManager* assetManager) {
  if (assetManager == nullptr) return;
  const auto& catalog = assetManager->GetCatalog();
  const CatalogEntry* entry = catalog.Find(desc.assetId);
  if (entry == nullptr && !rawRel.empty()) {
    entry = catalog.Find(std::filesystem::path(rawRel).stem().string());
  }
  if (entry == nullptr || !entry->atlasId.has_value() || !entry->atlasSlice.has_value()) {
    return;
  }
  float atlasW = 0.0f;
  float atlasH = 0.0f;
  if (SDL_Texture* tex = assetManager->GetTexture(entry->id)) {
    SDL_GetTextureSize(tex, &atlasW, &atlasH);
  }
  if ((atlasW <= 0.0f || atlasH <= 0.0f)) {
    if (const CatalogEntry* atlasEntry = catalog.Find(*entry->atlasId)) {
      ProbePngHeaderSize(assetManager->OpenAssetIO(atlasEntry->fullPath), atlasW, atlasH);
    }
  }
  if (atlasW > 0.0f && atlasH > 0.0f) {
    desc.assetId = entry->id;
    desc.atlasSlice = *entry->atlasSlice;
    desc.textureWidth = atlasW;
    desc.textureHeight = atlasH;
  }
}

std::unordered_map<int32_t, TilesetDef> ParseTilesetDefs(const Json& root, const std::string& ldtkDirRelPath,
                                                         const AssetManager* assetManager, TilemapData& outData,
                                                         int32_t& outFirstTileSize) {
  std::unordered_map<int32_t, TilesetDef> defs;
  outFirstTileSize = 0;
  if (!root.contains("defs") || !root["defs"].is_object()) {
    return defs;
  }
  const Json& defsObj = root["defs"];
  if (!defsObj.contains("tilesets") || !defsObj["tilesets"].is_array()) {
    return defs;
  }
  for (const auto& ts : defsObj["tilesets"]) {
    if (!ts.is_object()) continue;
    TilesetDef def;
    def.uid = SafeInt(ts, "uid", 0);
    const std::string rawRel = SafeString(ts, "relPath");
    def.desc.relPath = ResolveRelativePath(ldtkDirRelPath, rawRel);
    def.desc.assetId = SafeString(ts, "identifier");
    if (def.desc.assetId.empty() && !rawRel.empty()) {
      def.desc.assetId = std::filesystem::path(rawRel).stem().string();
    }
    def.desc.textureWidth = std::max(1.0f, static_cast<float>(SafeInt(ts, "pxWid", 256)));
    def.desc.textureHeight = std::max(1.0f, static_cast<float>(SafeInt(ts, "pxHei", 256)));
    def.desc.tileGridSize = std::max(1, SafeInt(ts, "tileGridSize", kDefaultTileSize));
    if (outFirstTileSize <= 0) {
      outFirstTileSize = def.desc.tileGridSize;
    }
    ResolveTilesetAtlasMetadata(def.desc, rawRel, assetManager);
    defs[def.uid] = def;
    if (!def.desc.assetId.empty()) {
      outData.tilesetAssets.emplace_back(def.desc.assetId, def.desc.relPath);
    }
  }
  return defs;
}

TilesetDef ResolveLayerTileset(const Json& layer, const std::unordered_map<int32_t, TilesetDef>& tilesets,
                               const std::string& ldtkDirRelPath, const AssetManager* assetManager) {
  int32_t uid = SafeInt(layer, "__tilesetDefUid", -1);
  if (uid < 0 && layer.contains("tilesetDefUid") && !layer["tilesetDefUid"].is_null()) {
    uid = SafeInt(layer, "tilesetDefUid", -1);
  }
  if (const auto it = tilesets.find(uid); it != tilesets.end()) {
    return it->second;
  }
  TilesetDef fallback;
  fallback.uid = uid;
  const std::string rawRel = SafeString(layer, "__tilesetRelPath");
  fallback.desc.relPath = ResolveRelativePath(ldtkDirRelPath, rawRel);
  fallback.desc.assetId =
      rawRel.empty() ? std::string{"default_tileset"} : std::filesystem::path(rawRel).stem().string();
  fallback.desc.tileGridSize = std::max(1, SafeInt(layer, "__gridSize", kDefaultTileSize));
  ResolveTilesetAtlasMetadata(fallback.desc, rawRel, assetManager);
  return fallback;
}

void AppendTileQuad(TileLayerMesh& mesh, const Json& tile, const TilesetDef& ts, const float gridSize,
                    const float layerOpacity) {
  int32_t pxX = 0;
  int32_t pxY = 0;
  int32_t srcX = 0;
  int32_t srcY = 0;
  if (!TryReadIntPair(tile, "px", pxX, pxY) || !TryReadIntPair(tile, "src", srcX, srcY)) {
    return;
  }
  const int32_t flipBits = SafeInt(tile, "f", 0);
  TileQuadDesc quad;
  quad.localX = static_cast<float>(pxX);
  quad.localY = static_cast<float>(pxY);
  quad.srcX = static_cast<float>(srcX);
  quad.srcY = static_cast<float>(srcY);
  quad.size = gridSize;
  quad.alpha = SafeFloat(tile, "a", 1.0f) * layerOpacity;
  quad.flipX = (flipBits & 1) != 0;
  quad.flipY = (flipBits & 2) != 0;
  TilemapBuilder::AppendStaticTileQuad(mesh, ts.desc, quad);
}

void ParseStaticTileLayer(const Json& layer, const TilesetDef& ts, const unsigned int renderLayer,
                          const float renderDepth, ChunkTemplate& outTemplate) {
  TileLayerMesh mesh;
  mesh.layerName = SafeString(layer, "__identifier", "Ground");
  mesh.tilesetAssetId = ts.desc.assetId;
  mesh.tilesetRelPath = ts.desc.relPath;
  mesh.renderLayer = renderLayer;
  mesh.renderDepth = renderDepth;

  const auto gridSize = static_cast<float>(std::max(1, SafeInt(layer, "__gridSize", ts.desc.tileGridSize)));
  const float opacity = SafeFloat(layer, "__opacity", 1.0f);

  size_t tileCount = 0;
  if (layer.contains("autoLayerTiles") && layer["autoLayerTiles"].is_array()) {
    tileCount += layer["autoLayerTiles"].size();
  }
  if (layer.contains("gridTiles") && layer["gridTiles"].is_array()) {
    tileCount += layer["gridTiles"].size();
  }
  TilemapBuilder::ReserveLayerMesh(mesh, tileCount);

  if (layer.contains("autoLayerTiles") && layer["autoLayerTiles"].is_array()) {
    for (const auto& tile : layer["autoLayerTiles"]) {
      AppendTileQuad(mesh, tile, ts, gridSize, opacity);
    }
  }
  if (layer.contains("gridTiles") && layer["gridTiles"].is_array()) {
    for (const auto& tile : layer["gridTiles"]) {
      AppendTileQuad(mesh, tile, ts, gridSize, opacity);
    }
  }

  if (!mesh.Vertices().empty()) {
    outTemplate.staticLayers.push_back(std::move(mesh));
  }
}

void AppendYSortTile(std::vector<YSortTileCmd>& outTiles, const Json& tile, const TilesetDef& ts,
                     const float gridSize) {
  int32_t pxX = 0;
  int32_t pxY = 0;
  int32_t srcX = 0;
  int32_t srcY = 0;
  if (!TryReadIntPair(tile, "px", pxX, pxY) || !TryReadIntPair(tile, "src", srcX, srcY)) {
    return;
  }
  const int32_t flipBits = SafeInt(tile, "f", 0);
  TileQuadDesc quad;
  quad.localX = static_cast<float>(pxX);
  quad.localY = static_cast<float>(pxY);
  quad.srcX = static_cast<float>(srcX);
  quad.srcY = static_cast<float>(srcY);
  quad.size = gridSize;
  quad.flipX = (flipBits & 1) != 0;
  quad.flipY = (flipBits & 2) != 0;
  TilemapBuilder::AppendYSortTile(outTiles, ts.desc, quad);
}

void ParseYSortLayer(const Json& layer, const TilesetDef& ts, ChunkTemplate& outTemplate) {
  const auto gridSize = static_cast<float>(std::max(1, SafeInt(layer, "__gridSize", ts.desc.tileGridSize)));
  std::vector<YSortTileCmd> layerTiles;

  if (layer.contains("autoLayerTiles") && layer["autoLayerTiles"].is_array()) {
    for (const auto& tile : layer["autoLayerTiles"]) {
      AppendYSortTile(layerTiles, tile, ts, gridSize);
    }
  }
  if (layer.contains("gridTiles") && layer["gridTiles"].is_array()) {
    for (const auto& tile : layer["gridTiles"]) {
      AppendYSortTile(layerTiles, tile, ts, gridSize);
    }
  }

  TilemapBuilder::GroupVerticalYSortTiles(layerTiles);
  for (auto& cmd : layerTiles) {
    outTemplate.ysortTiles.push_back(std::move(cmd));
  }
}

void ParseIntGridCsv(const Json& csv, const size_t maxCells, std::vector<uint8_t>& outCollisions,
                     const uint8_t overrideTileValue = 0) {
  const size_t count = std::min(csv.size(), maxCells);
  for (size_t i = 0; i < count; ++i) {
    const int32_t val = csv[i].is_number_integer() ? csv[i].get<int32_t>() : 0;
    if (val != 0) {
      outCollisions[i] = (overrideTileValue != 0) ? overrideTileValue : static_cast<uint8_t>(std::clamp(val, 0, 255));
    }
  }
}

void ParseLegacyIntGrid(const Json& cells, const size_t maxCells, std::vector<uint8_t>& outCollisions,
                        const uint8_t overrideTileValue = 0) {
  for (const auto& cell : cells) {
    if (!cell.is_object()) continue;
    const int32_t coordId = SafeInt(cell, "coordId", -1);
    if (coordId < 0 || static_cast<size_t>(coordId) >= maxCells) continue;
    const int32_t val = SafeInt(cell, "v", 0);
    if (val != 0) {
      outCollisions[static_cast<size_t>(coordId)] =
          (overrideTileValue != 0) ? overrideTileValue : static_cast<uint8_t>(std::clamp(val, 0, 255));
    }
  }
}

void ParseCollisionsLayer(const Json& layer, ParsedLevelRaw& outRaw, const uint8_t overrideTileValue = 0) {
  const int32_t cWid = std::clamp(SafeInt(layer, "__cWid", outRaw.rawGridW), 1, 512);
  const int32_t cHei = std::clamp(SafeInt(layer, "__cHei", outRaw.rawGridH), 1, 512);
  outRaw.rawGridW = cWid;
  outRaw.rawGridH = cHei;
  const auto maxCells = static_cast<size_t>(cWid) * static_cast<size_t>(cHei);
  if (outRaw.rawCollisions.size() < maxCells) {
    outRaw.rawCollisions.resize(maxCells, kTileEmpty);
  }

  if (layer.contains("intGridCsv") && layer["intGridCsv"].is_array()) {
    ParseIntGridCsv(layer["intGridCsv"], maxCells, outRaw.rawCollisions, overrideTileValue);
  } else if (layer.contains("intGrid") && layer["intGrid"].is_array()) {
    ParseLegacyIntGrid(layer["intGrid"], maxCells, outRaw.rawCollisions, overrideTileValue);
  }
}

void ParseFieldInstance(const Json& field, std::unordered_map<std::string, PropFieldVal>& outFields) {
  if (!field.is_object() || !field.contains("__identifier") || !field.contains("__value")) {
    return;
  }
  const std::string key = SafeString(field, "__identifier");
  const Json& val = field["__value"];
  if (key.empty() || val.is_null()) {
    return;
  }
  if (val.is_boolean()) {
    outFields[key] = val.get<bool>();
  } else if (val.is_number_integer()) {
    outFields[key] = val.get<int64_t>();
  } else if (val.is_number_float()) {
    outFields[key] = val.get<double>();
  } else if (val.is_string()) {
    outFields[key] = val.get<std::string>();
  }
}

PropSpawnDesc ParseSingleEntityInstance(const Json& ent, const uint32_t propIndex) {
  PropSpawnDesc desc;
  desc.identifier = SafeString(ent, "__identifier", "Prop");
  int32_t pxX = 0;
  int32_t pxY = 0;
  if (TryReadIntPair(ent, "px", pxX, pxY)) {
    desc.localX = static_cast<float>(pxX);
    desc.localY = static_cast<float>(pxY);
  }
  desc.width = static_cast<float>(SafeInt(ent, "width", kDefaultTileSize));
  desc.height = static_cast<float>(SafeInt(ent, "height", kDefaultTileSize));
  float pivX = 0.0f;
  float pivY = 0.0f;
  if (TryReadFloatPair(ent, "__pivot", pivX, pivY)) {
    desc.pivotX = pivX;
    desc.pivotY = pivY;
  }
  desc.propIndex = propIndex;

  if (ent.contains("fieldInstances") && ent["fieldInstances"].is_array()) {
    for (const auto& field : ent["fieldInstances"]) {
      ParseFieldInstance(field, desc.fields);
    }
  }
  return desc;
}

void ParseEntitiesLayer(const Json& layer, ChunkTemplate& outTemplate) {
  if (!layer.contains("entityInstances") || !layer["entityInstances"].is_array()) {
    return;
  }
  for (const auto& ent : layer["entityInstances"]) {
    if (!ent.is_object()) continue;
    const auto idx = static_cast<uint32_t>(outTemplate.propSpawns.size());
    outTemplate.propSpawns.push_back(ParseSingleEntityInstance(ent, idx));
  }
}

void ApplyStringLevelField(const std::string& id, const std::string& val, ChunkTemplate& outTemplate) {
  if (id == "biome" || id == "Biome") {
    outTemplate.biome = val;
  } else if (id == "edge_north" || id == "EdgeNorth") {
    outTemplate.edgeNorth = val;
  } else if (id == "edge_east" || id == "EdgeEast") {
    outTemplate.edgeEast = val;
  } else if (id == "edge_south" || id == "EdgeSouth") {
    outTemplate.edgeSouth = val;
  } else if (id == "edge_west" || id == "EdgeWest") {
    outTemplate.edgeWest = val;
  }
}

void ApplyKnownLevelField(const std::string& id, const Json& val, ChunkTemplate& outTemplate) {
  if ((id == "weight" || id == "Weight") && val.is_number()) {
    const double w = val.get<double>();
    if (std::isfinite(w)) {
      outTemplate.weight = std::max(0.0f, static_cast<float>(w));
    }
  } else if ((id == "is_border" || id == "IsBorder") && val.is_boolean()) {
    outTemplate.isBorder = val.get<bool>();
  } else if ((id == "is_palette" || id == "IsPalette") && val.is_boolean()) {
    outTemplate.isPalette = val.get<bool>();
  } else if (val.is_string()) {
    ApplyStringLevelField(id, val.get<std::string>(), outTemplate);
  }
}

void ParseLevelFields(const Json& level, ChunkTemplate& outTemplate) {
  if (outTemplate.identifier == "Border" || outTemplate.identifier == "__Border") {
    outTemplate.isBorder = true;
  }
  if (!level.contains("fieldInstances") || !level["fieldInstances"].is_array()) {
    return;
  }
  for (const auto& field : level["fieldInstances"]) {
    if (!field.is_object()) continue;
    ParseFieldInstance(field, outTemplate.fields);
    const auto valIt = field.find("__value");
    if (valIt != field.end()) {
      ApplyKnownLevelField(SafeString(field, "__identifier"), *valIt, outTemplate);
    }
  }
}

TilemapParseOptions EffectiveOptions(const TilemapParseOptions& explicitOpts) {
  const auto& defaultOpts = TilemapLoaderRegistry::GetDefaultParseOptions();
  TilemapParseOptions result = defaultOpts;
  if (!explicitOpts.collisionLayerRules.empty()) {
    result.collisionLayerRules = explicitOpts.collisionLayerRules;
  }
  if (!explicitOpts.ysortLayerMatches.empty()) {
    result.ysortLayerMatches = explicitOpts.ysortLayerMatches;
  }
  if (!explicitOpts.paletteMatches.empty()) {
    result.paletteMatches = explicitOpts.paletteMatches;
  }
  if (explicitOpts.socketAnchorTileValue != kTileSurface || defaultOpts.socketAnchorTileValue != kTileSurface) {
    result.socketAnchorTileValue = (explicitOpts.socketAnchorTileValue != kTileSurface)
                                       ? explicitOpts.socketAnchorTileValue
                                       : defaultOpts.socketAnchorTileValue;
  }
  if (!explicitOpts.sliceMultiChunkLevels) {
    result.sliceMultiChunkLevels = false;
  }
  return result;
}

bool ContainsCaseInsensitive(const std::string& haystack, const std::string& needle) noexcept {
  if (needle.empty()) {
    return true;
  }
  if (haystack.size() < needle.size()) {
    return false;
  }
  const auto it =
      std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(), [](const char c1, const char c2) {
        return std::tolower(static_cast<unsigned char>(c1)) == std::tolower(static_cast<unsigned char>(c2));
      });
  return it != haystack.end();
}

bool MatchesAnySubstringCaseInsensitive(const std::string& haystack, const std::vector<std::string>& needles) noexcept {
  return std::ranges::any_of(
      needles, [&](const auto& needle) { return !needle.empty() && ContainsCaseInsensitive(haystack, needle); });
}

struct CollisionMatchResult {
  bool matched = false;
  uint8_t overrideTileValue = 0;
};

CollisionMatchResult FindMatchingCollisionRule(const std::string& layerId, const std::string& layerType,
                                               const bool hasExplicitCollisionLayer,
                                               const std::vector<CollisionLayerRule>& rules) {
  if (!rules.empty()) {
    for (const auto& rule : rules) {
      if (!rule.layerMatch.empty() && ContainsCaseInsensitive(layerId, rule.layerMatch)) {
        return {true, rule.overrideTileValue};
      }
    }
    if (!hasExplicitCollisionLayer && layerType == "IntGrid") {
      return {true, 0};
    }
    return {false, 0};
  }
  if (ContainsCaseInsensitive(layerId, "collision")) {
    return {true, 0};
  }
  if (!hasExplicitCollisionLayer && layerType == "IntGrid") {
    return {true, 0};
  }
  return {false, 0};
}

bool LevelHasExplicitCollisionLayer(const Json& layers, const std::vector<CollisionLayerRule>& rules) {
  return std::ranges::any_of(layers, [&](const Json& layer) {
    if (!layer.is_object()) return false;
    const std::string id = SafeString(layer, "__identifier");
    if (!rules.empty()) {
      return std::ranges::any_of(rules, [&](const auto& rule) {
        return !rule.layerMatch.empty() && ContainsCaseInsensitive(id, rule.layerMatch);
      });
    }
    return ContainsCaseInsensitive(id, "collision");
  });
}

void ParseLevelLayer(const Json& layer, const std::unordered_map<int32_t, TilesetDef>& tilesets,
                     const std::string& ldtkDirRelPath, const AssetManager* assetManager,
                     const bool hasExplicitCollisionLayer, const TilemapParseOptions& options, float& nextStaticDepth,
                     ParsedLevelRaw& outRaw) {
  const std::string id = SafeString(layer, "__identifier");
  const std::string type = SafeString(layer, "__type");

  if (type == "Entities" || id == "Entities") {
    ParseEntitiesLayer(layer, outRaw.tmpl);
    return;
  }

  const TilesetDef ts = ResolveLayerTileset(layer, tilesets, ldtkDirRelPath, assetManager);
  if (MatchesAnySubstringCaseInsensitive(id, options.ysortLayerMatches)) {
    ParseYSortLayer(layer, ts, outRaw.tmpl);
    return;
  }

  const float layerDepth = nextStaticDepth;
  nextStaticDepth += static_cast<float>(kDefaultTileSize);

  const auto collisionMatch =
      FindMatchingCollisionRule(id, type, hasExplicitCollisionLayer, options.collisionLayerRules);
  if (collisionMatch.matched) {
    ParseCollisionsLayer(layer, outRaw, collisionMatch.overrideTileValue);
  }
  ParseStaticTileLayer(layer, ts, 0u, layerDepth, outRaw.tmpl);
}

ParsedLevelRaw ParseSingleLevel(const Json& level, const Json* externalLayerContainer,
                                const std::unordered_map<int32_t, TilesetDef>& tilesets,
                                const std::string& ldtkDirRelPath, const AssetManager* assetManager,
                                const int32_t defaultTileSize, const TilemapParseOptions& options) {
  ParsedLevelRaw raw;
  raw.tmpl.identifier = SafeString(level, "identifier", "Level");
  raw.tmpl.tileSize = defaultTileSize;

  raw.coord.worldX = SafeInt(level, "worldX", 0);
  raw.coord.worldY = SafeInt(level, "worldY", 0);
  raw.coord.pxWid = std::max(defaultTileSize, SafeInt(level, "pxWid", kDefaultChunkGridSize * defaultTileSize));
  raw.coord.pxHei = std::max(defaultTileSize, SafeInt(level, "pxHei", kDefaultChunkGridSize * defaultTileSize));

  raw.rawGridW = std::clamp(raw.coord.pxWid / defaultTileSize, 1, 512);
  raw.rawGridH = std::clamp(raw.coord.pxHei / defaultTileSize, 1, 512);
  raw.tmpl.gridWidth = std::min(raw.rawGridW, kMaxChunkGridSize);
  raw.tmpl.gridHeight = std::min(raw.rawGridH, kMaxChunkGridSize);
  raw.rawCollisions.assign(static_cast<size_t>(raw.rawGridW) * static_cast<size_t>(raw.rawGridH), kTileEmpty);

  ParseLevelFields(level, raw.tmpl);
  if (externalLayerContainer != nullptr && (!level.contains("fieldInstances") || !level["fieldInstances"].is_array())) {
    ParseLevelFields(*externalLayerContainer, raw.tmpl);
  }

  const Json& layerSource = (externalLayerContainer != nullptr) ? *externalLayerContainer : level;
  if (layerSource.contains("layerInstances") && layerSource["layerInstances"].is_array()) {
    const auto& layers = layerSource["layerInstances"];
    const bool hasExplicitCollisionLayer = LevelHasExplicitCollisionLayer(layers, options.collisionLayerRules);
    float nextStaticDepth = 0.0f;
    // Iterate in reverse so background layers (last in LDtk's array) are parsed before foreground layers.
    for (auto it = layers.rbegin(); it != layers.rend(); ++it) {
      if (it->is_object()) {
        ParseLevelLayer(*it, tilesets, ldtkDirRelPath, assetManager, hasExplicitCollisionLayer, options,
                        nextStaticDepth, raw);
      }
    }
  }
  return raw;
}

void CopyRawCollisionsToSingleChunk(const ParsedLevelRaw& raw, ChunkTemplate& outTmpl) noexcept {
  outTmpl.gridWidth = std::clamp(raw.rawGridW, 1, kMaxChunkGridSize);
  outTmpl.gridHeight = std::clamp(raw.rawGridH, 1, kMaxChunkGridSize);
  const size_t maxCells =
      std::min({raw.rawCollisions.size(),
                static_cast<size_t>(outTmpl.gridWidth) * static_cast<size_t>(outTmpl.gridHeight), kMaxChunkArea});
  for (size_t i = 0; i < maxCells; ++i) {
    outTmpl.collisions[i] = raw.rawCollisions[i];
  }
}

void SliceStaticLayersForSubChunk(const ChunkTemplate& full, const float subX0, const float subY0, const float chunkPxW,
                                  const float chunkPxH, ChunkTemplate& outSub) {
  const float subX1 = subX0 + chunkPxW - 0.5f;
  const float subY1 = subY0 + chunkPxH - 0.5f;
  for (const auto& layer : full.staticLayers) {
    TileLayerMesh subMesh;
    subMesh.layerName = layer.layerName;
    subMesh.tilesetAssetId = layer.tilesetAssetId;
    subMesh.tilesetRelPath = layer.tilesetRelPath;
    subMesh.renderLayer = layer.renderLayer;
    subMesh.renderDepth = layer.renderDepth;

    const auto& srcVerts = layer.Vertices();
    const size_t quadCount = srcVerts.size() / 4u;
    for (size_t q = 0; q < quadCount; ++q) {
      const auto& v0 = srcVerts[q * 4u];
      if (v0.position.x < subX0 - 0.5f || v0.position.x > subX1 || v0.position.y < subY0 - 0.5f ||
          v0.position.y > subY1) {
        continue;
      }
      auto& dstVerts = subMesh.MutableVertices();
      auto& dstIndices = subMesh.MutableIndices();
      const auto baseIdx = static_cast<int>(dstVerts.size());
      for (size_t k = 0; k < 4u; ++k) {
        SDL_Vertex vert = srcVerts[q * 4u + k];
        vert.position.x -= subX0;
        vert.position.y -= subY0;
        dstVerts.push_back(vert);
      }
      dstIndices.push_back(baseIdx + 0);
      dstIndices.push_back(baseIdx + 1);
      dstIndices.push_back(baseIdx + 2);
      dstIndices.push_back(baseIdx + 0);
      dstIndices.push_back(baseIdx + 2);
      dstIndices.push_back(baseIdx + 3);
    }
    if (!subMesh.Vertices().empty()) {
      outSub.staticLayers.push_back(std::move(subMesh));
    }
  }
}

void SliceYSortTilesForSubChunk(const ChunkTemplate& full, const float subX0, const float subY0, const float chunkPxW,
                                const float chunkPxH, ChunkTemplate& outSub) {
  const float subX1 = subX0 + chunkPxW - 0.5f;
  const float subY1 = subY0 + chunkPxH - 0.5f;
  for (const auto& ytile : full.ysortTiles) {
    if (ytile.localX < subX0 - 0.5f || ytile.localX > subX1 || ytile.localY < subY0 - 0.5f || ytile.localY > subY1) {
      continue;
    }
    YSortTileCmd cmd = ytile;
    cmd.localX -= subX0;
    cmd.localY -= subY0;
    cmd.sortLocalY -= subY0;
    outSub.ysortTiles.push_back(std::move(cmd));
  }
}

void SliceCollisionsForSubChunk(const ParsedLevelRaw& raw, const int32_t sx, const int32_t sy, const int32_t baseGridW,
                                const int32_t baseGridH, ChunkTemplate& outSub) noexcept {
  for (int32_t ly = 0; ly < baseGridH; ++ly) {
    const int32_t gy = sy * baseGridH + ly;
    if (gy < 0 || gy >= raw.rawGridH) continue;
    for (int32_t lx = 0; lx < baseGridW; ++lx) {
      const int32_t gx = sx * baseGridW + lx;
      if (gx < 0 || gx >= raw.rawGridW) continue;
      const auto srcIdx = static_cast<size_t>(gy) * static_cast<size_t>(raw.rawGridW) + static_cast<size_t>(gx);
      const auto dstIdx = static_cast<size_t>(ly) * static_cast<size_t>(baseGridW) + static_cast<size_t>(lx);
      if (srcIdx < raw.rawCollisions.size() && dstIdx < kMaxChunkArea) {
        outSub.collisions[dstIdx] = raw.rawCollisions[srcIdx];
      }
    }
  }
}

void SlicePropsForSubChunk(const ChunkTemplate& full, const float subX0, const float subY0, const float chunkPxW,
                           const float chunkPxH, ChunkTemplate& outSub) {
  const float subX1 = subX0 + chunkPxW;
  const float subY1 = subY0 + chunkPxH;
  const auto tileSz = static_cast<float>(full.tileSize);
  for (const auto& prop : full.propSpawns) {
    const bool isBoxRegion =
        (prop.pivotX == 0.0f && prop.pivotY == 0.0f && (prop.width > tileSz || prop.height > tileSz));
    if (isBoxRegion) {
      const float x0 = std::max(subX0, prop.localX);
      const float y0 = std::max(subY0, prop.localY);
      const float x1 = std::min(subX1, prop.localX + prop.width);
      const float y1 = std::min(subY1, prop.localY + prop.height);
      if (x1 > x0 && y1 > y0) {
        PropSpawnDesc clipped = prop;
        clipped.localX = x0 - subX0;
        clipped.localY = y0 - subY0;
        clipped.width = x1 - x0;
        clipped.height = y1 - y0;
        clipped.propIndex = static_cast<uint32_t>(outSub.propSpawns.size());
        outSub.propSpawns.push_back(std::move(clipped));
      }
    } else if (prop.localX >= subX0 && prop.localX < subX1 && prop.localY >= subY0 && prop.localY < subY1) {
      PropSpawnDesc moved = prop;
      moved.localX -= subX0;
      moved.localY -= subY0;
      moved.propIndex = static_cast<uint32_t>(outSub.propSpawns.size());
      outSub.propSpawns.push_back(std::move(moved));
    }
  }
}

std::string FindOpenEdgeTag(const ChunkTemplate& tmpl) {
  for (const auto* edge : {&tmpl.edgeNorth, &tmpl.edgeEast, &tmpl.edgeSouth, &tmpl.edgeWest}) {
    if (!edge->empty() && ChunkTemplate::IsOpenSocketTag(*edge)) {
      return *edge;
    }
  }
  return {};
}

int32_t FindSurfaceSubXOnRow(const ParsedLevelRaw& raw, const int32_t gy, const int32_t baseGridW, const int32_t cols,
                             const uint8_t socketAnchorTileValue) noexcept {
  if (gy < 0 || gy >= raw.rawGridH) {
    return cols / 2;
  }
  const auto rowOffset = static_cast<size_t>(gy) * static_cast<size_t>(raw.rawGridW);
  for (int32_t lx = 0; lx < raw.rawGridW; ++lx) {
    const size_t idx = rowOffset + static_cast<size_t>(lx);
    if (idx < raw.rawCollisions.size() && raw.rawCollisions[idx] == socketAnchorTileValue) {
      return std::clamp(lx / baseGridW, 0, cols - 1);
    }
  }
  return cols / 2;
}

int32_t FindSurfaceSubYOnCol(const ParsedLevelRaw& raw, const int32_t gx, const int32_t baseGridH, const int32_t rows,
                             const uint8_t socketAnchorTileValue) noexcept {
  if (gx < 0 || gx >= raw.rawGridW) {
    return rows / 2;
  }
  for (int32_t ly = 0; ly < raw.rawGridH; ++ly) {
    const size_t idx = static_cast<size_t>(ly) * static_cast<size_t>(raw.rawGridW) + static_cast<size_t>(gx);
    if (idx < raw.rawCollisions.size() && raw.rawCollisions[idx] == socketAnchorTileValue) {
      return std::clamp(ly / baseGridH, 0, rows - 1);
    }
  }
  return rows / 2;
}

std::string ResolveHorizontalOuterEdge(const ParsedLevelRaw& raw, const int32_t sx, const int32_t cols,
                                       const int32_t baseGridW, const int32_t boundaryGy,
                                       const std::string& levelEdgeTag, const uint8_t socketAnchorTileValue) {
  if (ChunkTemplate::IsOpenSocketTag(levelEdgeTag)) {
    return levelEdgeTag;
  }
  const int32_t targetSubX = FindSurfaceSubXOnRow(raw, boundaryGy, baseGridW, cols, socketAnchorTileValue);
  return (sx == targetSubX) ? levelEdgeTag : FindOpenEdgeTag(raw.tmpl);
}

std::string ResolveVerticalOuterEdge(const ParsedLevelRaw& raw, const int32_t sy, const int32_t rows,
                                     const int32_t baseGridH, const int32_t boundaryGx, const std::string& levelEdgeTag,
                                     const uint8_t socketAnchorTileValue) {
  if (ChunkTemplate::IsOpenSocketTag(levelEdgeTag)) {
    return levelEdgeTag;
  }
  const int32_t targetSubY = FindSurfaceSubYOnCol(raw, boundaryGx, baseGridH, rows, socketAnchorTileValue);
  return (sy == targetSubY) ? levelEdgeTag : FindOpenEdgeTag(raw.tmpl);
}

ChunkTemplate BuildSubChunkTemplate(const ParsedLevelRaw& raw, const int32_t sx, const int32_t sy, const int32_t cols,
                                    const int32_t rows, const int32_t baseGridW, const int32_t baseGridH,
                                    const uint8_t socketAnchorTileValue) {
  ChunkTemplate sub;
  sub.identifier = raw.tmpl.identifier + "__" + std::to_string(sx) + "_" + std::to_string(sy);
  sub.tileSize = raw.tmpl.tileSize;
  sub.gridWidth = baseGridW;
  sub.gridHeight = baseGridH;
  sub.weight = 0.0f;
  sub.biome = raw.tmpl.biome;
  sub.fields = raw.tmpl.fields;
  sub.fields["structure_id"] = raw.tmpl.identifier;
  sub.fields["sub_x"] = static_cast<int64_t>(sx);
  sub.fields["sub_y"] = static_cast<int64_t>(sy);
  sub.fields["span_w"] = static_cast<int64_t>(cols);
  sub.fields["span_h"] = static_cast<int64_t>(rows);

  sub.edgeNorth =
      (sy == 0) ? ResolveHorizontalOuterEdge(raw, sx, cols, baseGridW, 0, raw.tmpl.edgeNorth, socketAnchorTileValue)
                : "__Internal";
  sub.edgeSouth = (sy == rows - 1) ? ResolveHorizontalOuterEdge(raw, sx, cols, baseGridW, raw.rawGridH - 1,
                                                                raw.tmpl.edgeSouth, socketAnchorTileValue)
                                   : "__Internal";
  sub.edgeWest = (sx == 0)
                     ? ResolveVerticalOuterEdge(raw, sy, rows, baseGridH, 0, raw.tmpl.edgeWest, socketAnchorTileValue)
                     : "__Internal";
  sub.edgeEast = (sx == cols - 1) ? ResolveVerticalOuterEdge(raw, sy, rows, baseGridH, raw.rawGridW - 1,
                                                             raw.tmpl.edgeEast, socketAnchorTileValue)
                                  : "__Internal";

  const auto chunkPxW = static_cast<float>(baseGridW * raw.tmpl.tileSize);
  const auto chunkPxH = static_cast<float>(baseGridH * raw.tmpl.tileSize);
  const float subX0 = static_cast<float>(sx) * chunkPxW;
  const float subY0 = static_cast<float>(sy) * chunkPxH;

  SliceStaticLayersForSubChunk(raw.tmpl, subX0, subY0, chunkPxW, chunkPxH, sub);
  SliceYSortTilesForSubChunk(raw.tmpl, subX0, subY0, chunkPxW, chunkPxH, sub);
  SliceCollisionsForSubChunk(raw, sx, sy, baseGridW, baseGridH, sub);
  SlicePropsForSubChunk(raw.tmpl, subX0, subY0, chunkPxW, chunkPxH, sub);
  return sub;
}

void AppendParsedLevelOrSlices(ParsedLevelRaw&& raw, const int32_t baseGridW, const int32_t baseGridH,
                               const TilemapParseOptions& options, std::vector<LevelRawCoord>& outCoords,
                               TilemapData& projectData) {
  const int32_t cols = options.sliceMultiChunkLevels ? std::max(1, raw.rawGridW / baseGridW) : 1;
  const int32_t rows = options.sliceMultiChunkLevels ? std::max(1, raw.rawGridH / baseGridH) : 1;
  if (cols <= 1 && rows <= 1) {
    CopyRawCollisionsToSingleChunk(raw, raw.tmpl);
    outCoords.push_back(raw.coord);
    projectData.templates.push_back(std::move(raw.tmpl));
    return;
  }

  const int32_t chunkPxW = baseGridW * projectData.tileSize;
  const int32_t chunkPxH = baseGridH * projectData.tileSize;
  for (int32_t sy = 0; sy < rows; ++sy) {
    for (int32_t sx = 0; sx < cols; ++sx) {
      LevelRawCoord subCoord = raw.coord;
      subCoord.worldX = raw.coord.worldX + sx * chunkPxW;
      subCoord.worldY = raw.coord.worldY + sy * chunkPxH;
      subCoord.pxWid = chunkPxW;
      subCoord.pxHei = chunkPxH;
      outCoords.push_back(subCoord);
      projectData.templates.push_back(
          BuildSubChunkTemplate(raw, sx, sy, cols, rows, baseGridW, baseGridH, options.socketAnchorTileValue));
    }
  }
}

void NormalizeLevelGridCoords(std::vector<ChunkTemplate>& templates, const std::vector<LevelRawCoord>& rawCoords,
                              TilemapData& outData) {
  if (templates.empty()) {
    return;
  }
  int32_t minWorldX = std::numeric_limits<int32_t>::max();
  int32_t minWorldY = std::numeric_limits<int32_t>::max();
  for (const auto& rc : rawCoords) {
    minWorldX = std::min(minWorldX, rc.worldX);
    minWorldY = std::min(minWorldY, rc.worldY);
  }

  const int32_t chunkPxW = std::max(1, outData.chunkGridWidth * outData.tileSize);
  const int32_t chunkPxH = std::max(1, outData.chunkGridHeight * outData.tileSize);
  int32_t maxGridX = 0;
  int32_t maxGridY = 0;

  for (size_t i = 0; i < templates.size(); ++i) {
    templates[i].gridX = FloorDiv(rawCoords[i].worldX - minWorldX, chunkPxW);
    templates[i].gridY = FloorDiv(rawCoords[i].worldY - minWorldY, chunkPxH);
    maxGridX = std::max(maxGridX, templates[i].gridX);
    maxGridY = std::max(maxGridY, templates[i].gridY);
  }
  outData.gridCols = std::max(1, maxGridX + 1);
  outData.gridRows = std::max(1, maxGridY + 1);
}

const CatalogEntry* FindLdtkCatalogEntry(const AssetManager* assetManager, const std::string& path) {
  if (assetManager == nullptr) {
    return nullptr;
  }
  const auto& catalog = assetManager->GetCatalog();
  if (const auto* entry = catalog.Find(path)) {
    return entry;
  }
  const std::filesystem::path fsPath(path);
  if (const auto* entry = catalog.Find(fsPath.filename().string())) {
    return entry;
  }
  return catalog.Find(fsPath.stem().string());
}

std::string ResolveLdtkFullPath(const std::string& ldtkPath, const AssetManager* assetManager) {
  if (const auto* entry = FindLdtkCatalogEntry(assetManager, ldtkPath)) {
    return entry->fullPath;
  }
  const std::filesystem::path fsPath(ldtkPath);
  if (assetManager != nullptr && !fsPath.is_absolute()) {
    return assetManager->GetFullPath(ldtkPath);
  }
  return ldtkPath;
}

std::string ResolveLdtkDirRelPath(const std::string& ldtkPath, const std::string& fullPath,
                                  const AssetManager* assetManager) {
  const std::filesystem::path relParent = std::filesystem::path(ldtkPath).parent_path();
  if (!relParent.empty() && !relParent.is_absolute()) {
    return relParent.lexically_normal().generic_string();
  }
  if (assetManager != nullptr && !assetManager->GetBasePath().empty()) {
    const auto normParent = NormalizeDirectoryPath(std::filesystem::path(fullPath).parent_path().string());
    const auto normBase = NormalizeDirectoryPath(assetManager->GetBasePath());
    const auto rel = normParent.lexically_relative(normBase);
    if (!rel.empty() && rel != "." && *rel.begin() != "..") {
      return rel.generic_string();
    }
  }
  return {};
}

std::string ResolveSafeExternalLevelPath(std::string extRel, const std::string& ldtkDirRelPath,
                                         const std::string& ldtkDiskParentDir, const AssetManager* assetManager) {
  std::replace(extRel.begin(), extRel.end(), '\\', '/');
  if (HasAbsoluteOrRootPath(extRel)) {
    Logger::Error("LdtkParser: rejected absolute externalRelPath '" + extRel + "'");
    return {};
  }
  if (assetManager == nullptr) {
    const std::filesystem::path extNorm = std::filesystem::path(extRel).lexically_normal();
    if (HasEscapingTraversal(extNorm)) {
      Logger::Error("LdtkParser: rejected escaping externalRelPath '" + extRel + "'");
      return {};
    }
    return !ldtkDiskParentDir.empty()
               ? (NormalizeDirectoryPath(ldtkDiskParentDir) / extNorm).lexically_normal().string()
               : extNorm.generic_string();
  }
  const std::string resolvedRel = ResolveRelativePath(ldtkDirRelPath, extRel);
  if (resolvedRel.empty() || HasAbsoluteOrRootPath(resolvedRel) || HasEscapingTraversal(resolvedRel)) {
    Logger::Error("LdtkParser: rejected escaping externalRelPath '" + extRel + "'");
    return {};
  }
  const std::string readPath = ResolveLdtkFullPath(resolvedRel, assetManager);
  if (readPath.empty()) {
    Logger::Error("LdtkParser: cannot resolve external level '" + extRel + "'");
  }
  return readPath;
}

std::optional<Json> LoadExternalLevelJson(const Json& level, const std::string& ldtkDirRelPath,
                                          const std::string& ldtkDiskParentDir, const AssetManager* assetManager,
                                          bool& outHadExternalError, std::string* outResolvedPath = nullptr) {
  const bool inlineMissing = !level.contains("layerInstances") || level["layerInstances"].is_null();
  if (!inlineMissing || !level.contains("externalRelPath") || !level["externalRelPath"].is_string()) {
    return std::nullopt;
  }
  const std::string extRel = level["externalRelPath"].get<std::string>();
  if (extRel.empty()) return std::nullopt;

  const std::string readPath = ResolveSafeExternalLevelPath(extRel, ldtkDirRelPath, ldtkDiskParentDir, assetManager);
  if (readPath.empty()) {
    outHadExternalError = true;
    return std::nullopt;
  }
  const auto bytes = ReadFileViaSDL(readPath, assetManager);
  if (!bytes.has_value()) {
    Logger::Error("LdtkParser: failed to read external level '" + readPath + "'");
    outHadExternalError = true;
    return std::nullopt;
  }
  Json parsed = Json::parse(*bytes, nullptr, /*allow_exceptions=*/false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    Logger::Error("LdtkParser: invalid JSON in external level '" + readPath + "'");
    outHadExternalError = true;
    return std::nullopt;
  }
  if (outResolvedPath != nullptr) {
    *outResolvedPath = readPath;
  }
  return std::optional<Json>(std::in_place, std::move(parsed));
}

void ClassifyParsedLevel(ParsedLevelRaw&& raw, const TilemapParseOptions& options, TilemapData& projectData,
                         std::vector<ParsedLevelRaw>& playableLevels, int32_t& minGridW, int32_t& minGridH,
                         bool& foundExplicitBorder) {
  if (raw.tmpl.isBorder) {
    CopyRawCollisionsToSingleChunk(raw, raw.tmpl);
    projectData.borderTemplate = raw.tmpl;
    foundExplicitBorder = true;
    return;
  }
  if (raw.tmpl.isPalette || MatchesAnySubstringCaseInsensitive(raw.tmpl.identifier, options.paletteMatches) ||
      TilemapBuilder::IsPaletteTemplateName(raw.tmpl.identifier)) {
    raw.tmpl.isPalette = true;
    CopyRawCollisionsToSingleChunk(raw, raw.tmpl);
    projectData.paletteTemplates.push_back(std::move(raw.tmpl));
    return;
  }
  minGridW = std::min(minGridW, std::clamp(raw.rawGridW, 1, kMaxChunkGridSize));
  minGridH = std::min(minGridH, std::clamp(raw.rawGridH, 1, kMaxChunkGridSize));
  playableLevels.push_back(std::move(raw));
}

bool ParseAllLevels(const Json& levelsArray, const std::unordered_map<int, TilesetDef>& tilesets,
                    const std::string& ldtkDirRelPath, const std::string& ldtkDiskParentDir,
                    const AssetManager* assetManager, const TilemapParseOptions& options, TilemapData& projectData) {
  std::vector<ParsedLevelRaw> playableLevels;
  bool foundExplicitBorder = false;
  int32_t minGridW = std::numeric_limits<int32_t>::max();
  int32_t minGridH = std::numeric_limits<int32_t>::max();

  for (const auto& level : levelsArray) {
    if (!level.is_object()) continue;
    bool externalError = false;
    std::string extPath;
    const auto extJson =
        LoadExternalLevelJson(level, ldtkDirRelPath, ldtkDiskParentDir, assetManager, externalError, &extPath);
    if (externalError) {
      return false;
    }
    if (!extPath.empty() &&
        std::ranges::find(projectData.dependencyPaths, extPath) == projectData.dependencyPaths.end()) {
      projectData.dependencyPaths.push_back(std::move(extPath));
    }
    const Json* extPtr = extJson.has_value() ? &(*extJson) : nullptr;
    ParsedLevelRaw raw =
        ParseSingleLevel(level, extPtr, tilesets, ldtkDirRelPath, assetManager, projectData.tileSize, options);
    ClassifyParsedLevel(std::move(raw), options, projectData, playableLevels, minGridW, minGridH, foundExplicitBorder);
  }

  if (minGridW != std::numeric_limits<int32_t>::max()) {
    projectData.chunkGridWidth = minGridW;
    projectData.chunkGridHeight = minGridH;
  }

  std::vector<LevelRawCoord> rawCoords;
  for (auto& raw : playableLevels) {
    AppendParsedLevelOrSlices(std::move(raw), projectData.chunkGridWidth, projectData.chunkGridHeight, options,
                              rawCoords, projectData);
  }

  if (!foundExplicitBorder) {
    projectData.borderTemplate =
        ChunkTemplate::CreateSolidBorder(projectData.tileSize, projectData.chunkGridWidth, projectData.chunkGridHeight);
  }

  if (projectData.templates.empty() && foundExplicitBorder) {
    projectData.templates.push_back(projectData.borderTemplate);
    rawCoords.push_back(LevelRawCoord{});
  }

  NormalizeLevelGridCoords(projectData.templates, rawCoords, projectData);
  return true;
}

std::optional<TilemapData> ParseLdtkJsonImpl(const std::string& jsonText, const std::string& ldtkDirRelPath,
                                             const std::string& ldtkDiskParentDir, const AssetManager* assetManager,
                                             const TilemapParseOptions& options) {
  if (jsonText.empty()) {
    Logger::Error("LdtkParser: empty JSON string.");
    return std::nullopt;
  }

  const Json root = Json::parse(jsonText, nullptr, /*allow_exceptions=*/false);
  if (root.is_discarded() || !root.is_object()) {
    Logger::Error("LdtkParser: failed to parse JSON document.");
    return std::nullopt;
  }

  TilemapData projectData;
  projectData.sourceFormat = "ldtk";
  projectData.tileSize = std::max(1, SafeInt(root, "defaultGridSize", kDefaultTileSize));
  int32_t firstTilesetGridSize = 0;
  const auto tilesets = ParseTilesetDefs(root, ldtkDirRelPath, assetManager, projectData, firstTilesetGridSize);
  if (firstTilesetGridSize > 0 && !root.contains("defaultGridSize")) {
    projectData.tileSize = firstTilesetGridSize;
  }

  if (!root.contains("levels") || !root["levels"].is_array() || root["levels"].empty()) {
    Logger::Error("LdtkParser: no levels array found in LDtk JSON.");
    return std::nullopt;
  }

  const TilemapParseOptions effectiveOpts = EffectiveOptions(options);
  if (!ParseAllLevels(root["levels"], tilesets, ldtkDirRelPath, ldtkDiskParentDir, assetManager, effectiveOpts,
                      projectData)) {
    return std::nullopt;
  }
  return projectData;
}

}  // namespace

std::optional<TilemapData> LdtkParser::ParseFromJsonString(const std::string& jsonText,
                                                           const std::string& ldtkDirRelPath,
                                                           const TilemapParseOptions& options) {
  return ParseLdtkJsonImpl(jsonText, ldtkDirRelPath, /*ldtkDiskParentDir=*/ldtkDirRelPath, /*assetManager=*/nullptr,
                           options);
}

std::optional<TilemapData> LdtkParser::ParseFromFile(const std::string& ldtkPath, const AssetManager* assetManager,
                                                     const TilemapParseOptions& options) {
  const std::string fullPath = ResolveLdtkFullPath(ldtkPath, assetManager);
  if (fullPath.empty()) {
    Logger::Error("LdtkParser::ParseFromFile: invalid path '" + ldtkPath + "'");
    return std::nullopt;
  }

  const auto bytes = ReadFileViaSDL(fullPath, assetManager);
  if (!bytes.has_value()) {
    Logger::Error("LdtkParser::ParseFromFile: failed to read '" + fullPath + "'");
    return std::nullopt;
  }

  const std::string ldtkDirRelPath = ResolveLdtkDirRelPath(ldtkPath, fullPath, assetManager);
  const std::string diskParent = std::filesystem::path(fullPath).parent_path().lexically_normal().string();
  return ParseLdtkJsonImpl(*bytes, ldtkDirRelPath, diskParent, assetManager, options);
}

}  // namespace octarine::tilemap
