#include "Systems/TilemapSystem.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <unordered_set>

#include "AssetManager/AssetManager.h"
#include "Components/CameraComponents.h"
#include "Components/ChunkResidentComponent.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/PositionComponent.h"
#include "ECS/EntityPool.h"
#include "ECS/Registry.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "General/Constants.h"
#include "General/Logger.h"
#include "Renderer/RenderQueue.h"
#include "Tilemap/TilemapBuilder.h"
#include "Tilemap/TilemapLoader.h"
#include "Tilemap/TilemapMath.h"
#include "Tilemap/TilemapStitcher.h"

using octarine::tilemap::ActiveChunk;
using octarine::tilemap::ChunkTemplate;
using octarine::tilemap::GlobalTileToChunk;
using octarine::tilemap::GlobalTileToLocalTile;
using octarine::tilemap::kTileChannel6;
using octarine::tilemap::kTileChannel7;
using octarine::tilemap::kTileChasm;
using octarine::tilemap::kTileEmpty;
using octarine::tilemap::kTileHazard;
using octarine::tilemap::kTileSolid;
using octarine::tilemap::kTileSurface;
using octarine::tilemap::kTileWall;
using octarine::tilemap::MatchesCollisionMask;
using octarine::tilemap::PackChunkKey;
using octarine::tilemap::PropFieldVal;
using octarine::tilemap::PropSpawnDesc;
using octarine::tilemap::RaycastTilemap;
using octarine::tilemap::ResolveAABBVsTilemap;
using octarine::tilemap::ResolveCircleVsTilemap;
using octarine::tilemap::StitchMode;
using octarine::tilemap::TilemapBuilder;
using octarine::tilemap::TilemapData;
using octarine::tilemap::TilemapLoaderRegistry;
using octarine::tilemap::TilemapLoadOptions;
using octarine::tilemap::TilemapParseOptions;
using octarine::tilemap::TilemapStitcher;
using octarine::tilemap::TileRaycastHit;
using octarine::tilemap::WorldToChunk;
using octarine::tilemap::WorldToGlobalTile;

namespace {

constexpr unsigned int kDebugOverlayLayer = 950u;

void PopulateLuaFieldsTable(sol::state_view lua, sol::table& tbl,
                            const std::unordered_map<std::string, PropFieldVal>& fields) {
  for (const auto& [key, val] : fields) {
    std::visit([&](const auto& v) { tbl[key] = sol::make_object(lua, v); }, val);
  }
}

void RecordSpawnedEntity(Registry& registry, ActiveChunk& chunk, const Entity ent, const uint32_t propIndex) {
  if (!registry.IsAlive(ent)) {
    return;
  }
  registry.AddComponent<ChunkResidentComponent>(ent, ChunkResidentComponent(chunk.chunkX, chunk.chunkY, propIndex));
  if (registry.HasComponent<PositionComponent>(ent) && registry.HasComponent<GlobalTransformComponent>(ent)) {
    registry.GetComponent<GlobalTransformComponent>(ent).position = registry.GetComponent<PositionComponent>(ent).value;
  }
  chunk.spawnedProps.push_back(ent);
}

void RecordSpawnedResult(Registry& registry, ActiveChunk& chunk, const sol::object& retObj, const uint32_t propIndex) {
  if (retObj.is<Entity>()) {
    RecordSpawnedEntity(registry, chunk, retObj.as<Entity>(), propIndex);
  } else if (retObj.is<sol::table>()) {
    for (const auto& [_, elem] : retObj.as<sol::table>()) {
      if (elem.is<Entity>()) {
        RecordSpawnedEntity(registry, chunk, elem.as<Entity>(), propIndex);
      }
    }
  }
}

void ResetPooledChunk(ActiveChunk& chunk) noexcept {
  chunk.chunkX = 0;
  chunk.chunkY = 0;
  chunk.templatePtr = nullptr;
  chunk.snappedCamX = 0.0;
  chunk.snappedCamY = 0.0;
  chunk.snappedZoom = 0.0;
  chunk.snappedScaleX = 0.0F;
  chunk.snappedScaleY = 0.0F;
  chunk.hasSnappedVertices = false;
  chunk.spawnedProps.clear();
  for (auto& verts : chunk.layerScreenVertices) {
    verts.clear();
  }
}

void InitChunkScreenVertices(ActiveChunk& chunk) {
  chunk.snappedCamX = 0.0;
  chunk.snappedCamY = 0.0;
  chunk.snappedZoom = 0.0;
  chunk.snappedScaleX = 0.0F;
  chunk.snappedScaleY = 0.0F;
  chunk.hasSnappedVertices = false;
  if (chunk.templatePtr == nullptr) {
    for (auto& verts : chunk.layerScreenVertices) {
      verts.clear();
    }
    return;
  }
  const size_t layerCount = chunk.templatePtr->staticLayers.size();
  if (chunk.layerScreenVertices.size() < layerCount) {
    chunk.layerScreenVertices.resize(layerCount);
  }
  for (size_t i = 0; i < layerCount; ++i) {
    const auto& src = chunk.templatePtr->staticLayers[i].Vertices();
    chunk.layerScreenVertices[i].assign(src.begin(), src.end());
  }
  for (size_t i = layerCount; i < chunk.layerScreenVertices.size(); ++i) {
    chunk.layerScreenVertices[i].clear();
  }
}

void ComputeCameraCenter(Registry& registry, float& outCamX, float& outCamY, float& outViewW, float& outViewH,
                         float& outZoom) {
  outCamX = 0.0f;
  outCamY = 0.0f;
  outViewW = 1280.0f;
  outViewH = 720.0f;
  outZoom = 1.0f;

  if (const auto* cfg = registry.TryGet<GameConfig>()) {
    outViewW = static_cast<float>(cfg->windowWidth);
    outViewH = static_cast<float>(cfg->windowHeight);
  }
  if (const auto* cam = registry.TryGet<CameraComponent>()) {
    outZoom = (cam->zoom > 0.001f) ? cam->zoom : 1.0f;
    outCamX = cam->viewport.x;
    outCamY = cam->viewport.y;
    outViewW = (cam->viewport.w > 0.0f) ? cam->viewport.w : (outViewW / outZoom);
    outViewH = (cam->viewport.h > 0.0f) ? cam->viewport.h : (outViewH / outZoom);
  }
}

SDL_Texture* FindTextureByStemOrCatalog(AssetManager* assetManager, const std::string& relPath) {
  const std::string stem = std::filesystem::path(relPath).stem().string();
  if (SDL_Texture* tex = assetManager->GetTexture(stem)) {
    return tex;
  }
  if (const auto* entry = assetManager->GetCatalog().Find(stem)) {
    return assetManager->GetTexture(entry->id);
  }
  return nullptr;
}

void LoadSingleTilesetTexture(AssetManager& assetManager, const EngineContext& ctx, const std::string& assetId,
                              const std::string& relPath, std::vector<std::string>& outAcquiredIds) {
  const CatalogEntry* entry = assetManager.GetCatalog().Find(assetId);
  if (entry == nullptr && !relPath.empty()) {
    const std::string stem = std::filesystem::path(relPath).stem().string();
    entry = assetManager.GetCatalog().Find(stem);
  }
  if (entry != nullptr) {
    if (assetManager.Acquire(entry->id, ctx.sdlRenderer, ctx.mixer)) {
      outAcquiredIds.push_back(entry->id);
    }
    return;
  }
  if (assetManager.GetTexture(assetId) != nullptr) {
    return;
  }
  if (!relPath.empty()) {
    assetManager.AddTexture(ctx.sdlRenderer, assetId, relPath);
    if (assetManager.GetTexture(assetId) != nullptr) {
      // Tilesets with atlas gutters must never inherit linear/pixelart filtering when uncatalogued,
      // even if AssetManager::SetDefaultScaleMode runs later.
      assetManager.SetTextureScaleMode(assetId, ScaleMode::Nearest);
      if (assetManager.Acquire(assetId, ctx.sdlRenderer, ctx.mixer)) {
        outAcquiredIds.push_back(assetId);
      }
    }
  }
}

void RemapAllTemplatesToSlice(TilemapData& data, const std::string& assetId, const SDL_FRect& slice, const float atlasW,
                              const float atlasH) {
  for (auto& tmpl : data.templates) {
    TilemapBuilder::RemapTemplateToAtlasSlice(tmpl, assetId, slice, atlasW, atlasH);
  }
  for (auto& pal : data.paletteTemplates) {
    TilemapBuilder::RemapTemplateToAtlasSlice(pal, assetId, slice, atlasW, atlasH);
  }
  for (auto& [_, vars] : data.templateVariants) {
    for (auto& var : vars) {
      TilemapBuilder::RemapTemplateToAtlasSlice(var, assetId, slice, atlasW, atlasH);
    }
  }
  TilemapBuilder::RemapTemplateToAtlasSlice(data.borderTemplate, assetId, slice, atlasW, atlasH);
}

void ApplyUnremappedAtlasSlices(TilemapData& data, AssetManager& assetManager) {
  for (const auto& [assetId, relPath] : data.tilesetAssets) {
    std::string lookupId = assetId;
    auto slice = assetManager.GetAtlasSlice(lookupId);
    if (!slice.has_value() && !relPath.empty()) {
      const std::string stem = std::filesystem::path(relPath).stem().string();
      slice = assetManager.GetAtlasSlice(stem);
      if (slice.has_value()) lookupId = stem;
    }
    if (!slice.has_value()) continue;
    SDL_Texture* tex = assetManager.GetTexture(lookupId);
    float atlasW = 0.0f;
    float atlasH = 0.0f;
    if (tex == nullptr || !SDL_GetTextureSize(tex, &atlasW, &atlasH) || atlasW <= 0.0f || atlasH <= 0.0f) {
      continue;
    }
    RemapAllTemplatesToSlice(data, assetId, *slice, atlasW, atlasH);
  }
}

std::string ResolveCanonicalPath(const std::string& rawPath) {
  if (rawPath.empty()) return {};
  std::error_code ec;
  const auto canon = std::filesystem::weakly_canonical(std::filesystem::path(rawPath), ec);
  return ec ? rawPath : canon.string();
}

bool ReadFileStamp(const std::string& path, std::uintmax_t& outSize, std::filesystem::file_time_type& outMtime) {
  if (path.empty()) return false;
  std::error_code ec;
  const auto sz = std::filesystem::file_size(path, ec);
  if (ec) return false;
  const auto mt = std::filesystem::last_write_time(path, ec);
  if (ec) return false;
  outSize = sz;
  outMtime = mt;
  return true;
}

template <typename StampVec>
bool AreFileStampsCurrent(const StampVec& stamps) {
  if (stamps.empty()) return false;
  for (const auto& stamp : stamps) {
    std::uintmax_t curSize = 0;
    std::filesystem::file_time_type curMtime{};
    if (!ReadFileStamp(stamp.path, curSize, curMtime) || curSize != stamp.fileSize || curMtime != stamp.mtime) {
      return false;
    }
  }
  return true;
}

}  // namespace

std::optional<TilemapData> TilemapSystem::TryTakeParsedCache(const std::string& cacheKey, const std::string& formatHint,
                                                             const TilemapParseOptions& parseOptions,
                                                             const bool fromPak) {
  for (auto it = parsed_cache_.begin(); it != parsed_cache_.end(); ++it) {
    if (it->cacheKey != cacheKey || it->formatHint != formatHint || it->fromPak != fromPak ||
        !(it->parseOptions == parseOptions)) {
      continue;
    }
    if (!fromPak && !AreFileStampsCurrent(it->stamps)) {
      parsed_cache_.erase(it);
      return std::nullopt;
    }
    TilemapData copy = it->data;
    if (it != parsed_cache_.begin()) {
      ParsedCacheEntry entry = std::move(*it);
      parsed_cache_.erase(it);
      parsed_cache_.insert(parsed_cache_.begin(), std::move(entry));
    }
    ++parse_cache_hits_;
    return copy;
  }
  return std::nullopt;
}

void TilemapSystem::StoreParsedCache(const std::string& cacheKey, const std::string& fullPath,
                                     const std::string& formatHint, const TilemapParseOptions& parseOptions,
                                     const bool fromPak, const TilemapData& parsed) {
  if (cacheKey.empty()) return;
  ParsedCacheEntry entry;
  entry.cacheKey = cacheKey;
  entry.formatHint = formatHint;
  entry.parseOptions = parseOptions;
  entry.fromPak = fromPak;
  if (!fromPak) {
    std::uintmax_t sz = 0;
    std::filesystem::file_time_type mt{};
    if (!ReadFileStamp(fullPath, sz, mt)) {
      return;
    }
    entry.stamps.push_back(ParsedFileStamp{fullPath, sz, mt});
    for (const auto& depPath : parsed.dependencyPaths) {
      if (!ReadFileStamp(depPath, sz, mt)) {
        return;
      }
      entry.stamps.push_back(ParsedFileStamp{depPath, sz, mt});
    }
  }
  entry.data = parsed;
  std::erase_if(parsed_cache_, [&](const ParsedCacheEntry& e) {
    return e.cacheKey == cacheKey && e.formatHint == formatHint && e.fromPak == fromPak &&
           e.parseOptions == parseOptions;
  });
  parsed_cache_.insert(parsed_cache_.begin(), std::move(entry));
  if (parsed_cache_.size() > kMaxParsedCacheEntries) {
    parsed_cache_.resize(kMaxParsedCacheEntries);
  }
}

void TilemapSystem::TrackWatchedFiles() {
  file_watcher_ = FileWatcher{};
  if (!loaded_full_path_.empty()) {
    file_watcher_.Track(loaded_full_path_);
  }
  for (const auto& depPath : project_data_.dependencyPaths) {
    if (!depPath.empty()) {
      file_watcher_.Track(depPath);
    }
  }
}

void TilemapSystem::InvokeOnReloadCallback() {
  const sol::protected_function cb = on_reload_callback_;
  if (!cb.valid()) return;
  const sol::protected_function_result res = cb(map_revision_, hot_reload_count_);
  if (!res.valid()) {
    const sol::error err = res;
    Logger::ErrorLua("TilemapSystem::on_reload callback failed: " + std::string(err.what()));
  }
}

void TilemapSystem::SetOnReload(sol::protected_function callback) { on_reload_callback_ = std::move(callback); }

void TilemapSystem::ClearOnReload() { on_reload_callback_ = sol::lua_nil; }

void TilemapSystem::ClearParseCache() { parsed_cache_.clear(); }

bool TilemapSystem::LoadFromData(Registry& registry, TilemapData data, const TilemapLoadOptions& options,
                                 const std::string& sourceLabel) {
  return LoadFromDataInternal(registry, std::move(data), options, sourceLabel, /*preSlicedForAtlas=*/false);
}

bool TilemapSystem::LoadFromDataInternal(Registry& registry, TilemapData data, const TilemapLoadOptions& options,
                                         const std::string& sourceLabel, const bool preSlicedForAtlas) {
  if (data.templates.empty() && !data.borderTemplate.isBorder) {
    return false;
  }

  std::vector<std::string> previousAcquired = std::move(acquired_tileset_ids_);
  acquired_tileset_ids_.clear();

  Unload(registry);
  loaded_path_ = sourceLabel.empty() ? "<data>" : sourceLabel;
  loaded_full_path_.clear();
  loaded_format_hint_ = options.formatHint;
  loaded_parse_options_ = options.parseOptions;
  default_solid_mask_ = options.defaultSolidMask;
  default_raycast_mask_ = options.defaultRaycastMask;
  tile_scale_ = std::clamp(options.tileScale, 0.25f, 16.0f);
  variant_count_ = std::clamp(options.variantCount, 1, 16);
  TilemapBuilder::ApplyWorldTileScale(data, tile_scale_);
  InvokeVariantGenerator(data, variant_count_, options.seed);
  project_data_ = std::move(data);
  stitch_mode_ = options.stitchMode;
  seed_ = options.seed;
  ysort_layer_ = options.ysortLayer;
  SetWindowRadii(options.loadRadius, options.unloadRadius);
  const size_t maxPool = MaxChunkPoolSize();
  // Keep active_chunks_ bucket growth unmodified so UpdateActiveWindow chunk eviction
  // and prop-destroy order remain bit-exact with pre-pool runs.
  chunk_pool_.reserve(maxPool);
  ++map_revision_;
  is_loaded_ = true;
  RebuildTemplateLookupCaches();
  ApplyStaticLayerMaterials();

  EnsureTilesetTexturesLoaded(registry, preSlicedForAtlas);
  if (!previousAcquired.empty()) {
    if (auto* assetManager = registry.TryGet<AssetManager>()) {
      assetManager->ReleaseAll(previousAcquired);
    }
  }

  float camX = 0.0f, camY = 0.0f, viewW = 1280.0f, viewH = 720.0f, zoom = 1.0f;
  ComputeCameraCenter(registry, camX, camY, viewW, viewH, zoom);
  camera_chunk_x_ = WorldToChunk(camX + viewW * 0.5f, GetChunkPixelWidth());
  camera_chunk_y_ = WorldToChunk(camY + viewH * 0.5f, GetChunkPixelHeight());
  UpdateActiveWindow(registry, camera_chunk_x_, camera_chunk_y_);
  return true;
}

bool TilemapSystem::Load(Registry& registry, const std::string& path, const TilemapLoadOptions& options) {
  const auto* assetManager = registry.TryGet<AssetManager>();
  const bool fromPak = (assetManager != nullptr && assetManager->GetAssetPak() != nullptr);
  const std::string fullPath =
      (assetManager != nullptr && !std::filesystem::path(path).is_absolute()) ? assetManager->GetFullPath(path) : path;
  const std::string cacheKey = fromPak ? path : ResolveCanonicalPath(fullPath);

  std::optional<TilemapData> parsed = TryTakeParsedCache(cacheKey, options.formatHint, options.parseOptions, fromPak);
  if (!parsed.has_value()) {
    ++parse_cache_misses_;
    parsed = TilemapLoaderRegistry::LoadFromFile(path, assetManager, options.formatHint, options.parseOptions);
    if (!parsed.has_value()) {
      return false;
    }
    StoreParsedCache(cacheKey, fullPath, options.formatHint, options.parseOptions, fromPak, *parsed);
  }

  const bool preSlicedForAtlas = (assetManager != nullptr && parsed->sourceFormat == "ldtk");
  if (!LoadFromDataInternal(registry, std::move(*parsed), options, path, preSlicedForAtlas)) {
    return false;
  }

  loaded_path_ = path;
  loaded_full_path_ = fullPath;
  loaded_format_hint_ = options.formatHint;
  loaded_parse_options_ = options.parseOptions;
  TrackWatchedFiles();
  return true;
}

bool TilemapSystem::LoadFromJsonString(Registry& registry, const std::string& jsonText,
                                       const TilemapLoadOptions& options, const std::string& baseDirRelPath) {
  const std::string formatHint = options.formatHint.empty() ? "ldtk" : options.formatHint;
  auto parsed = TilemapLoaderRegistry::LoadFromMemory(jsonText, baseDirRelPath, formatHint, options.parseOptions);
  if (!parsed.has_value()) {
    return false;
  }
  return LoadFromDataInternal(registry, std::move(*parsed), options, "<memory>", /*preSlicedForAtlas=*/false);
}

void TilemapSystem::Unload(Registry& registry) {
  DespawnAllChunkProps(registry);
  active_chunks_.clear();
  ClearChunkPool();
  chunk_overrides_.clear();
  resolved_overrides_.clear();
  template_by_id_.clear();
  consumed_props_.clear();
  if (!acquired_tileset_ids_.empty()) {
    if (auto* assetManager = registry.TryGet<AssetManager>()) {
      assetManager->ReleaseAll(acquired_tileset_ids_);
    }
    acquired_tileset_ids_.clear();
  }
  file_watcher_ = FileWatcher{};
  loaded_path_.clear();
  loaded_full_path_.clear();
  loaded_format_hint_.clear();
  project_data_ = TilemapData{};
  cached_texture_gen_ = 0;
  ++map_revision_;
  is_loaded_ = false;
}

bool TilemapSystem::Reload(Registry& registry) {
  if (!is_loaded_ || loaded_path_.empty() || loaded_path_.front() == '<') {
    return false;
  }
  const auto* assetManager = registry.TryGet<AssetManager>();
  const bool fromPak = (assetManager != nullptr && assetManager->GetAssetPak() != nullptr);
  ++parse_cache_misses_;
  auto parsed =
      TilemapLoaderRegistry::LoadFromFile(loaded_path_, assetManager, loaded_format_hint_, loaded_parse_options_);
  if (!parsed.has_value()) {
    Logger::Warn("TilemapSystem::Reload: keeping existing templates after parse failure in '" + loaded_path_ + "'");
    return false;
  }
  const std::string cacheKey = fromPak ? loaded_path_ : ResolveCanonicalPath(loaded_full_path_);
  StoreParsedCache(cacheKey, loaded_full_path_, loaded_format_hint_, loaded_parse_options_, fromPak, *parsed);

  std::vector<std::string> previousAcquired = std::move(acquired_tileset_ids_);
  acquired_tileset_ids_.clear();

  DespawnAllChunkProps(registry);
  active_chunks_.clear();
  ClearChunkPool();
  TilemapBuilder::ApplyWorldTileScale(*parsed, tile_scale_);
  InvokeVariantGenerator(*parsed, variant_count_, seed_);
  const bool preSlicedForAtlas = (assetManager != nullptr && parsed->sourceFormat == "ldtk");
  project_data_ = std::move(*parsed);
  RebuildTemplateLookupCaches();
  ApplyStaticLayerMaterials();
  EnsureTilesetTexturesLoaded(registry, preSlicedForAtlas);
  if (!previousAcquired.empty()) {
    if (auto* am = registry.TryGet<AssetManager>()) {
      am->ReleaseAll(previousAcquired);
    }
  }
  TrackWatchedFiles();
  UpdateActiveWindow(registry, camera_chunk_x_, camera_chunk_y_);
  ++hot_reload_count_;
  ++map_revision_;
  InvokeOnReloadCallback();
  Logger::Info("TilemapSystem: hot-reloaded '" + loaded_path_ + "'");
  return true;
}

bool TilemapSystem::PollHotReload(Registry& registry, const float deltaTime, const float pollIntervalSeconds) {
  if (!is_loaded_ || loaded_full_path_.empty()) {
    return false;
  }
  hot_reload_accum_ += deltaTime;
  if (hot_reload_accum_ < pollIntervalSeconds) {
    return false;
  }
  hot_reload_accum_ = 0.0f;
  const auto changed = file_watcher_.Poll();
  if (changed.empty()) {
    return false;
  }
  return Reload(registry);
}

void TilemapSystem::SetStitchMode(Registry& registry, const StitchMode mode, const uint32_t seed) {
  if (stitch_mode_ == mode && seed_ == seed) {
    return;
  }
  const bool seedChanged = (seed_ != seed);
  stitch_mode_ = mode;
  seed_ = seed;
  ++map_revision_;
  if (!is_loaded_) {
    return;
  }
  RecycleAllActiveChunks(registry);
  if (seedChanged && variant_count_ > 1) {
    InvokeVariantGenerator(project_data_, variant_count_, seed_);
    cached_texture_gen_ = 0;
    RefreshTemplateTextureCache(registry.TryGet<AssetManager>());
  }
  RebuildTemplateLookupCaches();
  ApplyStaticLayerMaterials();
  UpdateActiveWindow(registry, camera_chunk_x_, camera_chunk_y_);
}

void TilemapSystem::SetWindowRadii(const int32_t loadRadius, const int32_t unloadRadius) {
  load_radius_ = std::max(0, loadRadius);
  unload_radius_ = std::max(load_radius_, unloadRadius);
  const size_t maxPool = MaxChunkPoolSize();
  if (chunk_pool_.size() > maxPool) {
    chunk_pool_.resize(maxPool);
  }
}

void TilemapSystem::SetPropSpawner(sol::protected_function callback) { prop_spawner_ = std::move(callback); }

void TilemapSystem::ClearPropSpawner() { prop_spawner_ = sol::lua_nil; }

void TilemapSystem::SetVariantGenerator(octarine::tilemap::VariantGeneratorFn generator) {
  variant_generator_ = std::move(generator);
}

void TilemapSystem::ClearVariantGenerator() { variant_generator_ = {}; }

void TilemapSystem::InvokeVariantGenerator(TilemapData& data, const int32_t variantCount, const uint32_t seed) const {
  if (variant_generator_) {
    variant_generator_(data, variantCount, seed);
    return;
  }
  TilemapLoaderRegistry::ApplyVariantGenerator(data, variantCount, seed);
}

const ChunkTemplate* TilemapSystem::ResolveVariantForChunk(const ChunkTemplate* baseTmpl, const int32_t chunkX,
                                                           const int32_t chunkY) const noexcept {
  if (baseTmpl != nullptr && baseTmpl->cachedVariants != nullptr && !baseTmpl->cachedVariants->empty()) {
    const uint64_t h = octarine::tilemap::HashChunkCoord(chunkX, chunkY, seed_ ^ 0xA5A55A5Au);
    const auto& variants = *baseTmpl->cachedVariants;
    return &variants[static_cast<size_t>(h % variants.size())];
  }
  return baseTmpl;
}

void TilemapSystem::RebuildTemplateLookupCaches() {
  template_by_id_.clear();
  resolved_overrides_.clear();

  auto bindVariants = [&](ChunkTemplate& tmpl) {
    const auto varIt = project_data_.templateVariants.find(tmpl.identifier);
    tmpl.cachedVariants =
        (varIt != project_data_.templateVariants.end() && !varIt->second.empty()) ? &varIt->second : nullptr;
  };

  for (auto& tmpl : project_data_.templates) {
    bindVariants(tmpl);
    if (!tmpl.identifier.empty()) {
      template_by_id_.emplace(tmpl.identifier, &tmpl);
    }
  }
  bindVariants(project_data_.borderTemplate);

  for (const auto& [key, tmplId] : chunk_overrides_) {
    const ChunkTemplate* baseTmpl = FindTemplateById(tmplId);
    if (baseTmpl != nullptr) {
      const auto ux = static_cast<uint32_t>(static_cast<uint64_t>(key) >> 32u);
      const auto uy = static_cast<uint32_t>(static_cast<uint64_t>(key) & 0xFFFFFFFFu);
      resolved_overrides_.emplace(key,
                                  ResolveVariantForChunk(baseTmpl, static_cast<int32_t>(ux), static_cast<int32_t>(uy)));
    }
  }
}

const ChunkTemplate* TilemapSystem::FindTemplateById(const std::string& templateId) const noexcept {
  if (templateId.empty()) {
    return nullptr;
  }
  if (project_data_.borderTemplate.identifier == templateId) {
    return &project_data_.borderTemplate;
  }
  if (const auto it = template_by_id_.find(templateId); it != template_by_id_.end()) {
    return it->second;
  }
  for (const auto& tmpl : project_data_.templates) {
    if (tmpl.identifier == templateId) {
      return &tmpl;
    }
  }
  return nullptr;
}

bool TilemapSystem::SetChunkOverride(Registry& registry, const int32_t chunkX, const int32_t chunkY,
                                     const std::string& templateId) {
  const int64_t key = PackChunkKey(chunkX, chunkY);
  if (templateId.empty()) {
    chunk_overrides_.erase(key);
    resolved_overrides_.erase(key);
  } else {
    const ChunkTemplate* baseTmpl = is_loaded_ ? FindTemplateById(templateId) : nullptr;
    if (is_loaded_ && baseTmpl == nullptr) {
      return false;
    }
    chunk_overrides_[key] = templateId;
    if (baseTmpl != nullptr) {
      resolved_overrides_[key] = ResolveVariantForChunk(baseTmpl, chunkX, chunkY);
    } else {
      resolved_overrides_.erase(key);
    }
  }
  ++map_revision_;

  if (const auto it = active_chunks_.find(key); it != active_chunks_.end()) {
    UnloadChunk(registry, it->second);
    it->second.templatePtr = nullptr;
    it->second.templatePtr = GetChunkTemplate(chunkX, chunkY);
    InitChunkScreenVertices(it->second);
    SpawnChunkProps(registry, it->second);
  }
  return true;
}

void TilemapSystem::ClearChunkOverrides(Registry& registry) {
  if (chunk_overrides_.empty()) {
    return;
  }
  chunk_overrides_.clear();
  resolved_overrides_.clear();
  ++map_revision_;
  if (!is_loaded_) {
    return;
  }
  RecycleAllActiveChunks(registry);
  UpdateActiveWindow(registry, camera_chunk_x_, camera_chunk_y_);
}

std::string TilemapSystem::GetChunkTemplateId(const int32_t chunkX, const int32_t chunkY) const {
  const ChunkTemplate* tmpl = GetChunkTemplate(chunkX, chunkY);
  return tmpl != nullptr ? tmpl->identifier : std::string{};
}

void TilemapSystem::MarkPropConsumed(const int32_t chunkX, const int32_t chunkY, const uint32_t propIndex) {
  if (propIndex >= 256u) {
    return;
  }
  consumed_props_[PackChunkKey(chunkX, chunkY)].Set(propIndex);
}

bool TilemapSystem::IsPropConsumed(const int32_t chunkX, const int32_t chunkY,
                                   const uint32_t propIndex) const noexcept {
  if (propIndex >= 256u) {
    return false;
  }
  const auto it = consumed_props_.find(PackChunkKey(chunkX, chunkY));
  if (it == consumed_props_.end()) {
    return false;
  }
  return it->second.Test(propIndex);
}

void TilemapSystem::EnsureTilesetTexturesLoaded(Registry& registry, const bool preSlicedForAtlas) {
  auto* assetManager = registry.TryGet<AssetManager>();
  const auto* ctx = registry.TryGet<EngineContext>();
  if (assetManager != nullptr && ctx != nullptr && ctx->sdlRenderer != nullptr) {
    for (const auto& [assetId, relPath] : project_data_.tilesetAssets) {
      LoadSingleTilesetTexture(*assetManager, *ctx, assetId, relPath, acquired_tileset_ids_);
    }
  }
  if (assetManager != nullptr && !preSlicedForAtlas) {
    ApplyUnremappedAtlasSlices(project_data_, *assetManager);
  }
  cached_texture_gen_ = 0;
  RefreshTemplateTextureCache(assetManager);
}

void TilemapSystem::RefreshTemplateTextureCache(AssetManager* assetManager) {
  const uint64_t currentGen = (assetManager != nullptr) ? assetManager->TextureGeneration() : 0u;
  if (cached_texture_gen_ != 0u && cached_texture_gen_ == currentGen) {
    return;
  }
  auto refreshTmpl = [&](ChunkTemplate& tmpl) {
    for (auto& layer : tmpl.staticLayers) {
      layer.cachedTexture = ResolveTilesetTexture(assetManager, layer.tilesetAssetId);
    }
    for (auto& ytile : tmpl.ysortTiles) {
      ytile.cachedTexture = ResolveTilesetTexture(assetManager, ytile.tilesetAssetId);
    }
  };
  for (auto& tmpl : project_data_.templates) {
    refreshTmpl(tmpl);
  }
  for (auto& [_, varList] : project_data_.templateVariants) {
    for (auto& var : varList) {
      refreshTmpl(var);
    }
  }
  refreshTmpl(project_data_.borderTemplate);
  cached_texture_gen_ = currentGen;
}

SDL_Texture* TilemapSystem::ResolveTilesetTexture(AssetManager* assetManager, const std::string& assetId) const {
  if (assetManager == nullptr || assetId.empty()) {
    return nullptr;
  }
  if (SDL_Texture* tex = assetManager->GetTexture(assetId)) {
    return tex;
  }
  for (const auto& [aid, relPath] : project_data_.tilesetAssets) {
    if (aid == assetId) {
      return FindTextureByStemOrCatalog(assetManager, relPath);
    }
  }
  return nullptr;
}

size_t TilemapSystem::MaxChunkPoolSize() const noexcept {
  if (unload_radius_ >= 3) {
    return kMaxChunkPoolSize;
  }
  const int32_t clamped = std::max(0, unload_radius_);
  const auto side = static_cast<size_t>(clamped) * 2u + 1u;
  return std::min(kMaxChunkPoolSize, side * side);
}

void TilemapSystem::RecycleActiveChunkNode(ActiveChunkMap::node_type node) {
  if (node.empty()) {
    return;
  }
  ResetPooledChunk(node.mapped());
  if (chunk_pool_.size() < MaxChunkPoolSize()) {
    chunk_pool_.push_back(std::move(node));
  }
}

TilemapSystem::ActiveChunkMap::iterator TilemapSystem::EvictActiveChunk(Registry& registry,
                                                                        const ActiveChunkMap::iterator it,
                                                                        const size_t maxPool) {
  UnloadChunk(registry, it->second);
  const auto nextIt = std::next(it);
  if (chunk_pool_.size() < maxPool) {
    RecycleActiveChunkNode(active_chunks_.extract(it));
  } else {
    active_chunks_.erase(it);
  }
  return nextIt;
}

void TilemapSystem::RecycleAllActiveChunks(Registry& registry) {
  const size_t maxPool = MaxChunkPoolSize();
  for (auto it = active_chunks_.begin(); it != active_chunks_.end();) {
    it = EvictActiveChunk(registry, it, maxPool);
  }
}

void TilemapSystem::ClearChunkPool() noexcept { std::vector<ActiveChunkMap::node_type>{}.swap(chunk_pool_); }

void TilemapSystem::UpdateActiveWindow(Registry& registry, const int32_t centerChunkX, const int32_t centerChunkY) {
  if (!is_loaded_) {
    return;
  }
  camera_chunk_x_ = centerChunkX;
  camera_chunk_y_ = centerChunkY;

  // Step 1: Unload chunks outside the outer hysteresis ring (unload_radius_), recycling their
  // heap nodes and layerScreenVertices buffers into the bounded pool.
  const size_t maxPool = MaxChunkPoolSize();
  for (auto it = active_chunks_.begin(); it != active_chunks_.end();) {
    const int32_t dx = std::abs(it->second.chunkX - centerChunkX);
    const int32_t dy = std::abs(it->second.chunkY - centerChunkY);
    if (dx > unload_radius_ || dy > unload_radius_) {
      it = EvictActiveChunk(registry, it, maxPool);
    } else {
      ++it;
    }
  }

  // Step 2: Load missing chunks inside the inner window (load_radius_).
  for (int32_t cy = centerChunkY - load_radius_; cy <= centerChunkY + load_radius_; ++cy) {
    for (int32_t cx = centerChunkX - load_radius_; cx <= centerChunkX + load_radius_; ++cx) {
      const int64_t key = PackChunkKey(cx, cy);
      if (!active_chunks_.contains(key)) {
        LoadChunk(registry, cx, cy);
      }
    }
  }
}

void TilemapSystem::LoadChunk(Registry& registry, const int32_t chunkX, const int32_t chunkY) {
  const int64_t key = PackChunkKey(chunkX, chunkY);
  if (!chunk_pool_.empty()) {
    ActiveChunkMap::node_type node = std::move(chunk_pool_.back());
    chunk_pool_.pop_back();
    node.key() = key;
    ActiveChunk& chunk = node.mapped();
    chunk.chunkX = chunkX;
    chunk.chunkY = chunkY;
    chunk.templatePtr = GetChunkTemplate(chunkX, chunkY);
    InitChunkScreenVertices(chunk);
    SpawnChunkProps(registry, chunk);
    active_chunks_.insert(std::move(node));
    ++chunk_pool_reuses_;
    return;
  }
  ActiveChunk chunk;
  chunk.chunkX = chunkX;
  chunk.chunkY = chunkY;
  chunk.templatePtr = GetChunkTemplate(chunkX, chunkY);
  InitChunkScreenVertices(chunk);
  SpawnChunkProps(registry, chunk);
  active_chunks_.emplace(key, std::move(chunk));
}

void TilemapSystem::UnloadChunk(Registry& registry, ActiveChunk& chunk) {
  auto* pool = registry.TryGet<EntityPoolManager>();
  for (const Entity ent : chunk.spawnedProps) {
    if (!registry.IsAlive(ent)) {
      continue;
    }
    if (pool != nullptr && registry.HasTag<PoolableTag>(ent)) {
      registry.RemoveComponent<ChunkResidentComponent>(ent);
      pool->Park(registry, ent);
    } else {
      registry.BlamEntity(ent);
    }
  }
  chunk.spawnedProps.clear();
}

void TilemapSystem::DespawnAllChunkProps(Registry& registry) {
  for (auto& [key, chunk] : active_chunks_) {
    UnloadChunk(registry, chunk);
  }
}

namespace {

bool ShouldSpawnProp(const PropSpawnDesc& prop, const int32_t chunkX, const int32_t chunkY,
                     const uint32_t seed) noexcept {
  const PropFieldVal* chanceVal = nullptr;
  for (const auto& [key, val] : prop.fields) {
    if (key == "spawn_chance") {
      chanceVal = &val;
      break;
    }
    if (key == "SpawnChance" && chanceVal == nullptr) {
      chanceVal = &val;
    }
  }
  if (chanceVal == nullptr) {
    return true;
  }
  double chance = 1.0;
  if (const auto* d = std::get_if<double>(chanceVal)) {
    chance = *d;
  } else if (const auto* i = std::get_if<int64_t>(chanceVal)) {
    chance = static_cast<double>(*i);
  }
  if (chance >= 1.0) {
    return true;
  }
  const uint64_t rollHash =
      octarine::tilemap::HashChunkCoord(chunkX, chunkY, seed ^ ((prop.propIndex + 1u) * 0x9E3779B9u));
  const double roll01 = static_cast<double>(rollHash & 0x00FFFFFFu) / static_cast<double>(0x01000000u);
  return roll01 < std::clamp(chance, 0.0, 1.0);
}

sol::table BuildPropFieldsTable(sol::state_view& lua, const PropSpawnDesc& prop, sol::table& emptyFieldsTbl) {
  if (prop.fields.empty()) {
    if (!emptyFieldsTbl.valid() || !emptyFieldsTbl.empty()) {
      emptyFieldsTbl = lua.create_table();
    }
    return emptyFieldsTbl;
  }
  sol::table fieldsTbl = lua.create_table(0, static_cast<int>(prop.fields.size()));
  PopulateLuaFieldsTable(lua, fieldsTbl, prop.fields);
  return fieldsTbl;
}

}  // namespace

void TilemapSystem::SpawnChunkProps(Registry& registry, ActiveChunk& chunk) const {
  if (chunk.templatePtr == nullptr || !prop_spawner_.valid()) {
    return;
  }
  const auto originX = static_cast<float>(chunk.chunkX * GetChunkPixelWidth());
  const auto originY = static_cast<float>(chunk.chunkY * GetChunkPixelHeight());
  sol::state_view lua(prop_spawner_.lua_state());
  sol::table emptyFieldsTbl;

  for (const PropSpawnDesc& prop : chunk.templatePtr->propSpawns) {
    if (IsPropConsumed(chunk.chunkX, chunk.chunkY, prop.propIndex) ||
        !ShouldSpawnProp(prop, chunk.chunkX, chunk.chunkY, seed_)) {
      continue;
    }

    const sol::table fieldsTbl = BuildPropFieldsTable(lua, prop, emptyFieldsTbl);

    const float worldX = originX + prop.localX;
    const float worldY = originY + prop.localY;
    auto res = prop_spawner_(prop.identifier, worldX, worldY, fieldsTbl, chunk.chunkX, chunk.chunkY, prop.propIndex);
    if (!res.valid()) {
      const sol::error err = res;
      Logger::ErrorLua(std::string("tilemap prop_spawner error: ") + err.what());
      continue;
    }
    if (res.return_count() > 0) {
      RecordSpawnedResult(registry, chunk, res.get<sol::object>(), prop.propIndex);
    }
  }
}

void TilemapSystem::Tick(Registry* registry) {
  if (registry == nullptr || !is_loaded_) {
    return;
  }

  float camX = 0.0f, camY = 0.0f, viewW = 1280.0f, viewH = 720.0f, zoom = 1.0f;
  ComputeCameraCenter(*registry, camX, camY, viewW, viewH, zoom);

  const int32_t centerChunkX = WorldToChunk(camX + viewW * 0.5f, GetChunkPixelWidth());
  const int32_t centerChunkY = WorldToChunk(camY + viewH * 0.5f, GetChunkPixelHeight());
  if (centerChunkX != camera_chunk_x_ || centerChunkY != camera_chunk_y_ || active_chunks_.empty()) {
    UpdateActiveWindow(*registry, centerChunkX, centerChunkY);
  }

  auto* renderQueue = registry->TryGet<RenderQueue>();
  if (renderQueue == nullptr) {
    return;
  }
  auto* assetManager = registry->TryGet<AssetManager>();
  SubmitChunkRenderCommands(*registry, *renderQueue, assetManager, camX, camY, viewW, viewH, zoom);
  if (show_chunk_bounds_ || show_collision_overlay_) {
    SubmitDebugOverlays(*renderQueue, camX, camY, zoom);
  }
}

namespace {

struct TilemapSnapTransform {
  double camX = 0.0;
  double camY = 0.0;
  double zoom = 1.0;
  float scaleX = 1.0F;
  float scaleY = 1.0F;
};

// Step a finite float by 1 ULP without calling libm `nextafterf` (which sets FP exception/errno
// state and prevents Clang/GCC from inlining and SIMD-vectorizing the tile quad loop).
constexpr float NextFloatUp(const float x) noexcept {
  if (x >= std::numeric_limits<float>::max()) {
    return x;
  }
  if (x == 0.0F) {
    return std::bit_cast<float>(std::uint32_t{1U});
  }
  const auto bits = std::bit_cast<std::uint32_t>(x);
  const std::uint32_t nextBits = (x > 0.0F) ? (bits + 1U) : (bits - 1U);
  return std::bit_cast<float>(nextBits);
}

constexpr float NextFloatDown(const float x) noexcept {
  if (x <= std::numeric_limits<float>::lowest()) {
    return x;
  }
  if (x == 0.0F) {
    return std::bit_cast<float>(std::uint32_t{0x80000001U});
  }
  const auto bits = std::bit_cast<std::uint32_t>(x);
  const std::uint32_t nextBits = (x < 0.0F) ? (bits + 1U) : (bits - 1U);
  return std::bit_cast<float>(nextBits);
}

constexpr double kExactFloatIntLimit = 16777216.0;

[[nodiscard]] bool IsExactUnitScaleTargetPx(const double targetPx) noexcept {
  return std::isfinite(targetPx) && std::abs(targetPx) < kExactFloatIntLimit;
}

[[nodiscard]] bool TryComputeUnitScaleQuadBounds(const double worldStart, const double worldSize, const double camCoord,
                                                 const double zoom, float& outMin, float& outMax) noexcept {
  const double startTargetPx = std::round((worldStart - camCoord) * zoom);
  const double endTargetPx = std::round((worldStart + worldSize - camCoord) * zoom);
  if (!IsExactUnitScaleTargetPx(startTargetPx) || !IsExactUnitScaleTargetPx(endTargetPx)) {
    return false;
  }
  outMin = static_cast<float>(startTargetPx);
  outMax = static_cast<float>(endTargetPx);
  if (outMax <= outMin) {
    outMax = outMin + 1.0F;
  }
  return true;
}

}  // namespace

namespace octarine::tilemap {

// Snap unified world-space vertex positions onto exact physical render-target pixels
// (`scene_texture_`) and guard against software-renderer truncation (`fcvtzs`) toward zero.
float SnapTargetPixelToLogical(const double targetPx, const float safeScale) noexcept {
  if (safeScale == 1.0F && IsExactUnitScaleTargetPx(targetPx)) {
    return static_cast<float>(targetPx);
  }
  const auto scale = static_cast<double>(safeScale);
  auto logical = static_cast<float>(targetPx / scale);
  const auto targetPxF = static_cast<float>(targetPx);
  for (int i = 0; i < 8; ++i) {
    const float prod = logical * safeScale;
    if (targetPx > 0.0 && prod < targetPxF) {
      logical = NextFloatUp(logical);
    } else if (targetPx < 0.0 && prod > targetPxF) {
      logical = NextFloatDown(logical);
    } else {
      break;
    }
  }
  return logical;
}

void ComputeSnappedLogicalQuadBounds(const double worldStart, const double worldSize, const double camCoord,
                                     const double zoom, const float renderScale, float& outMin,
                                     float& outMax) noexcept {
  const float safeScale = (renderScale > 0.001F) ? renderScale : 1.0F;
  if (safeScale == 1.0F && TryComputeUnitScaleQuadBounds(worldStart, worldSize, camCoord, zoom, outMin, outMax)) {
    return;
  }
  const auto scale = static_cast<double>(safeScale);
  const double startTargetPx = std::round((worldStart - camCoord) * zoom * scale);
  const double endTargetPx = std::round((worldStart + worldSize - camCoord) * zoom * scale);
  const double spanPx = std::max(1.0, endTargetPx - startTargetPx);

  outMin = SnapTargetPixelToLogical(startTargetPx, safeScale);
  outMax = SnapTargetPixelToLogical(endTargetPx, safeScale);
  if (outMax <= outMin) {
    outMax = outMin + (1.0F / safeScale);
  }
  const auto minSpan = static_cast<float>(spanPx);
  for (int i = 0; i < 8; ++i) {
    if ((outMax - outMin) * safeScale >= minSpan) {
      break;
    }
    outMax = NextFloatUp(outMax);
  }
}

}  // namespace octarine::tilemap

namespace {

float SnapWorldToLogicalTargetPixel(const double worldCoord, const double camCoord, const double zoom,
                                    const float renderScale) noexcept {
  const float safeScale = (renderScale > 0.001F) ? renderScale : 1.0F;
  const double targetPx = std::round((worldCoord - camCoord) * zoom * static_cast<double>(safeScale));
  return octarine::tilemap::SnapTargetPixelToLogical(targetPx, safeScale);
}

void ComputeSnappedLogicalSpan(const double worldStart, const double worldSize, const double camCoord,
                               const double zoom, const float renderScale, float& outPos, float& outSize) noexcept {
  float outMax = 0.0F;
  octarine::tilemap::ComputeSnappedLogicalQuadBounds(worldStart, worldSize, camCoord, zoom, renderScale, outPos,
                                                     outMax);
  outSize = outMax - outPos;
}

void SnapStaticQuadVertices(const SDL_Vertex* localQuad, SDL_Vertex* screenQuad, const double worldOriginX,
                            const double worldOriginY, const TilemapSnapTransform& xform) noexcept {
  const auto localX0 = static_cast<double>(localQuad[0].position.x);
  const auto localY0 = static_cast<double>(localQuad[0].position.y);
  const auto localW = static_cast<double>(localQuad[2].position.x) - localX0;
  const auto localH = static_cast<double>(localQuad[2].position.y) - localY0;

  float minX = 0.0F;
  float maxX = 0.0F;
  float minY = 0.0F;
  float maxY = 0.0F;
  octarine::tilemap::ComputeSnappedLogicalQuadBounds(worldOriginX + localX0, localW, xform.camX, xform.zoom,
                                                     xform.scaleX, minX, maxX);
  octarine::tilemap::ComputeSnappedLogicalQuadBounds(worldOriginY + localY0, localH, xform.camY, xform.zoom,
                                                     xform.scaleY, minY, maxY);

  screenQuad[0].position = SDL_FPoint{minX, minY};
  screenQuad[1].position = SDL_FPoint{maxX, minY};
  screenQuad[2].position = SDL_FPoint{maxX, maxY};
  screenQuad[3].position = SDL_FPoint{minX, maxY};
}

void SnapStaticLayerVertices(const std::vector<SDL_Vertex>& localVerts, std::vector<SDL_Vertex>& screenVerts,
                             const double worldOriginX, const double worldOriginY,
                             const TilemapSnapTransform& xform) noexcept {
  if (screenVerts.size() % 4u == 0u) {
    const size_t quadCount = screenVerts.size() / 4u;
    for (size_t q = 0; q < quadCount; ++q) {
      SnapStaticQuadVertices(&localVerts[q * 4u], &screenVerts[q * 4u], worldOriginX, worldOriginY, xform);
    }
    return;
  }
  for (size_t v = 0; v < screenVerts.size(); ++v) {
    const auto& localPos = localVerts[v].position;
    screenVerts[v].position.x = SnapWorldToLogicalTargetPixel(worldOriginX + static_cast<double>(localPos.x),
                                                              xform.camX, xform.zoom, xform.scaleX);
    screenVerts[v].position.y = SnapWorldToLogicalTargetPixel(worldOriginY + static_cast<double>(localPos.y),
                                                              xform.camY, xform.zoom, xform.scaleY);
  }
}

void SubmitChunkStaticLayers(ActiveChunk& chunk, RenderQueue& renderQueue, const double worldOriginX,
                             const double worldOriginY, const TilemapSnapTransform& xform) {
  const bool needsSnap = !chunk.hasSnappedVertices || chunk.snappedCamX != xform.camX ||
                         chunk.snappedCamY != xform.camY || chunk.snappedZoom != xform.zoom ||
                         chunk.snappedScaleX != xform.scaleX || chunk.snappedScaleY != xform.scaleY;

  for (size_t layerIdx = 0; layerIdx < chunk.templatePtr->staticLayers.size(); ++layerIdx) {
    const auto& layer = chunk.templatePtr->staticLayers[layerIdx];
    const auto& localVerts = layer.Vertices();
    const auto& indices = layer.Indices();
    auto& screenVerts = chunk.layerScreenVertices[layerIdx];
    if (screenVerts.empty() || indices.empty()) continue;

    if (needsSnap) {
      SnapStaticLayerVertices(localVerts, screenVerts, worldOriginX, worldOriginY, xform);
    }

    SDL_Texture* tex = layer.cachedTexture;
    auto& cmd = renderQueue.EmplaceTileChunk(layer.renderLayer, layer.renderDepth, tex, octarine::BlendMode::Blend,
                                             /*clipId=*/0, layer.materialId);
    cmd.vertices = screenVerts.data();
    cmd.indices = indices.data();
    cmd.vertexCount = static_cast<int>(screenVerts.size());
    cmd.indexCount = static_cast<int>(indices.size());
    cmd.texture = tex;
    cmd.blendMode = SDL_BLENDMODE_BLEND;
  }

  if (needsSnap) {
    chunk.snappedCamX = xform.camX;
    chunk.snappedCamY = xform.camY;
    chunk.snappedZoom = xform.zoom;
    chunk.snappedScaleX = xform.scaleX;
    chunk.snappedScaleY = xform.scaleY;
    chunk.hasSnappedVertices = true;
  }
}

void SubmitChunkYSortTiles(const ActiveChunk& chunk, RenderQueue& renderQueue, const unsigned int ysortLayer,
                           const std::uint8_t ysortMaterialId, const double worldOriginX, const double worldOriginY,
                           const TilemapSnapTransform& xform, const float minVisX, const float maxVisX,
                           const float minVisY, const float maxVisY) {
  const auto originXf = static_cast<float>(worldOriginX);
  const auto originYf = static_cast<float>(worldOriginY);
  for (const auto& ytile : chunk.templatePtr->ysortTiles) {
    const float tileX = originXf + ytile.localX;
    const float tileY = originYf + ytile.localY;
    if (tileX + ytile.width < minVisX || tileX > maxVisX || tileY + ytile.height < minVisY || tileY > maxVisY) {
      continue;
    }
    SDL_Texture* tex = ytile.cachedTexture;
    const float worldSortY = originYf + ytile.sortLocalY;
    auto& scmd = renderQueue.EmplaceSprite(ysortLayer, worldSortY, tex, octarine::BlendMode::Blend, /*clipId=*/0,
                                           ysortMaterialId);
    ComputeSnappedLogicalSpan(worldOriginX + static_cast<double>(ytile.localX), static_cast<double>(ytile.width),
                              xform.camX, xform.zoom, xform.scaleX, scmd.destX, scmd.destW);
    ComputeSnappedLogicalSpan(worldOriginY + static_cast<double>(ytile.localY), static_cast<double>(ytile.height),
                              xform.camY, xform.zoom, xform.scaleY, scmd.destY, scmd.destH);
    scmd.srcRect = ytile.srcRect;
    scmd.rotation = 0.0f;
    scmd.pivot = SDL_FPoint{0.0f, 0.0f};
    scmd.flip = ytile.flip;
    scmd.texture = tex;
    scmd.colorMod = SDL_Color{Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max};
    scmd.blendMode = SDL_BLENDMODE_BLEND;
  }
}

void SubmitChunkBoundsOverlay(RenderQueue& renderQueue, const float sx, const float sy, const float sw,
                              const float sh) {
  constexpr SDL_Color kBoundColor{0, 220, 255, 190};
  const SDL_FPoint p0{sx, sy};
  const SDL_FPoint p1{sx + sw, sy};
  const SDL_FPoint p2{sx + sw, sy + sh};
  const SDL_FPoint p3{sx, sy + sh};
  renderQueue.EmplaceLine(kDebugOverlayLayer, 0.0f) = {p0, p1, 1.5f, kBoundColor, SDL_BLENDMODE_BLEND};
  renderQueue.EmplaceLine(kDebugOverlayLayer, 0.0f) = {p1, p2, 1.5f, kBoundColor, SDL_BLENDMODE_BLEND};
  renderQueue.EmplaceLine(kDebugOverlayLayer, 0.0f) = {p2, p3, 1.5f, kBoundColor, SDL_BLENDMODE_BLEND};
  renderQueue.EmplaceLine(kDebugOverlayLayer, 0.0f) = {p3, p0, 1.5f, kBoundColor, SDL_BLENDMODE_BLEND};
}

SDL_Color CollisionValueToDebugColor(const uint8_t val) noexcept {
  switch (val) {
    case kTileChasm:
      return SDL_Color{70, 110, 255, 110};
    case kTileHazard:
      return SDL_Color{255, 180, 30, 120};
    case kTileSurface:
      return SDL_Color{235, 210, 120, 90};
    case kTileWall:
      return SDL_Color{160, 80, 220, 140};
    case kTileChannel6:
      return SDL_Color{50, 205, 50, 120};
    case kTileChannel7:
      return SDL_Color{255, 105, 180, 120};
    case kTileSolid:
    default:
      return SDL_Color{255, 60, 60, 110};
  }
}

void SubmitChunkCollisionOverlay(RenderQueue& renderQueue, const ChunkTemplate& tmpl, const float sx, const float sy,
                                 const float tileScreenSize) {
  for (int32_t ty = 0; ty < tmpl.gridHeight; ++ty) {
    for (int32_t tx = 0; tx < tmpl.gridWidth; ++tx) {
      const uint8_t val = tmpl.GetCollisionLocal(tx, ty);
      if (val == kTileEmpty) continue;
      auto& sq = renderQueue.EmplaceSquare(kDebugOverlayLayer, 0.0f);
      sq.destRect = SDL_FRect{sx + static_cast<float>(tx) * tileScreenSize,
                              sy + static_cast<float>(ty) * tileScreenSize, tileScreenSize, tileScreenSize};
      sq.color = CollisionValueToDebugColor(val);
      sq.rotation = 0.0f;
      sq.pivot = SDL_FPoint{0.0f, 0.0f};
      sq.blendMode = SDL_BLENDMODE_BLEND;
    }
  }
}

}  // namespace

void TilemapSystem::SubmitChunkRenderCommands(Registry& registry, RenderQueue& renderQueue, AssetManager* assetManager,
                                              const float camX, const float camY, const float viewW, const float viewH,
                                              const float zoom) {
  RefreshTemplateTextureCache(assetManager);
  const auto chunkPxW = static_cast<float>(GetChunkPixelWidth());
  const auto chunkPxH = static_cast<float>(GetChunkPixelHeight());
  const auto cullMargin = static_cast<float>(project_data_.tileSize) * 2.0f;

  TilemapSnapTransform snapXform{};
  snapXform.camX = static_cast<double>(camX);
  snapXform.camY = static_cast<double>(camY);
  snapXform.zoom = static_cast<double>(zoom);
  if (const auto* ctx = registry.TryGet<EngineContext>()) {
    const float fallbackScale = (ctx->sceneRenderScale > 0.001F) ? ctx->sceneRenderScale : 1.0F;
    snapXform.scaleX = (ctx->sceneRenderScaleX > 0.001F) ? ctx->sceneRenderScaleX : fallbackScale;
    snapXform.scaleY = (ctx->sceneRenderScaleY > 0.001F) ? ctx->sceneRenderScaleY : fallbackScale;
  }

  const float minVisX = camX - cullMargin;
  const float maxVisX = camX + viewW + cullMargin;
  const float minVisY = camY - cullMargin;
  const float maxVisY = camY + viewH + cullMargin;

  for (auto& [key, chunk] : active_chunks_) {
    if (chunk.templatePtr == nullptr) continue;
    const auto worldOriginX = static_cast<double>(chunk.chunkX) * static_cast<double>(chunkPxW);
    const auto worldOriginY = static_cast<double>(chunk.chunkY) * static_cast<double>(chunkPxH);
    const auto worldOriginXf = static_cast<float>(worldOriginX);
    const auto worldOriginYf = static_cast<float>(worldOriginY);

    if (worldOriginXf + chunkPxW < minVisX || worldOriginXf > maxVisX || worldOriginYf + chunkPxH < minVisY ||
        worldOriginYf > maxVisY) {
      continue;
    }

    SubmitChunkStaticLayers(chunk, renderQueue, worldOriginX, worldOriginY, snapXform);
    SubmitChunkYSortTiles(chunk, renderQueue, ysort_layer_, ysort_material_id_, worldOriginX, worldOriginY, snapXform,
                          minVisX, maxVisX, minVisY, maxVisY);
  }
}

void TilemapSystem::SubmitDebugOverlays(RenderQueue& renderQueue, const float camX, const float camY,
                                        const float zoom) const {
  const auto chunkPxW = static_cast<float>(GetChunkPixelWidth());
  const auto chunkPxH = static_cast<float>(GetChunkPixelHeight());
  const float tileScreenSize = static_cast<float>(project_data_.tileSize) * zoom;

  for (const auto& [key, chunk] : active_chunks_) {
    const float worldOriginX = static_cast<float>(chunk.chunkX) * chunkPxW;
    const float worldOriginY = static_cast<float>(chunk.chunkY) * chunkPxH;
    const float sx = (worldOriginX - camX) * zoom;
    const float sy = (worldOriginY - camY) * zoom;

    if (show_chunk_bounds_) {
      SubmitChunkBoundsOverlay(renderQueue, sx, sy, chunkPxW * zoom, chunkPxH * zoom);
    }
    if (show_collision_overlay_ && chunk.templatePtr != nullptr) {
      SubmitChunkCollisionOverlay(renderQueue, *chunk.templatePtr, sx, sy, tileScreenSize);
    }
  }
}

const ChunkTemplate* TilemapSystem::GetChunkTemplate(const int32_t chunkX, const int32_t chunkY) const noexcept {
  if (!is_loaded_) {
    return nullptr;
  }
  const int64_t key = PackChunkKey(chunkX, chunkY);
  if (const auto it = active_chunks_.find(key); it != active_chunks_.end() && it->second.templatePtr != nullptr) {
    return it->second.templatePtr;
  }
  if (!resolved_overrides_.empty()) {
    if (const auto ovIt = resolved_overrides_.find(key); ovIt != resolved_overrides_.end()) {
      return ovIt->second;
    }
  }
  const ChunkTemplate* baseTmpl = TilemapStitcher::SelectTemplate(project_data_, stitch_mode_, seed_, chunkX, chunkY);
  return ResolveVariantForChunk(baseTmpl, chunkX, chunkY);
}

uint8_t TilemapSystem::GetTileByGlobalCoord(const int32_t globalTx, const int32_t globalTy) const noexcept {
  if (!is_loaded_) {
    return kTileEmpty;
  }
  const int32_t cx = GlobalTileToChunk(globalTx, project_data_.chunkGridWidth);
  const int32_t cy = GlobalTileToChunk(globalTy, project_data_.chunkGridHeight);
  const ChunkTemplate* tmpl = GetChunkTemplate(cx, cy);
  if (tmpl == nullptr) {
    return kTileEmpty;
  }
  const int32_t lx = GlobalTileToLocalTile(globalTx, project_data_.chunkGridWidth);
  const int32_t ly = GlobalTileToLocalTile(globalTy, project_data_.chunkGridHeight);
  return tmpl->GetCollisionLocal(lx, ly);
}

uint8_t TilemapSystem::GetTileAt(const float worldX, const float worldY) const noexcept {
  if (!is_loaded_) {
    return kTileEmpty;
  }
  const int32_t gx = WorldToGlobalTile(worldX, project_data_.tileSize);
  const int32_t gy = WorldToGlobalTile(worldY, project_data_.tileSize);
  return GetTileByGlobalCoord(gx, gy);
}

bool TilemapSystem::IsSolidAt(const float worldX, const float worldY,
                              const std::optional<uint8_t> collisionMask) const noexcept {
  const uint8_t mask = collisionMask.value_or(default_solid_mask_);
  return MatchesCollisionMask(GetTileAt(worldX, worldY), mask);
}

TileRaycastHit TilemapSystem::Raycast(const float x0, const float y0, const float x1, const float y1,
                                      const std::optional<uint8_t> collisionMask) const noexcept {
  if (!is_loaded_) {
    return TileRaycastHit{false, x1, y1, 0.0f, 0.0f, std::hypot(x1 - x0, y1 - y0), kTileEmpty, 0, 0};
  }
  const uint8_t mask = collisionMask.value_or(default_raycast_mask_);
  octarine::tilemap::ChunkTileQueryCache tileCache(
      project_data_.chunkGridWidth, project_data_.chunkGridHeight,
      [this](const int32_t cx, const int32_t cy) noexcept { return GetChunkTemplate(cx, cy); });
  return RaycastTilemap(x0, y0, x1, y1, project_data_.tileSize, mask, tileCache);
}

glm::vec2 TilemapSystem::ResolveCircle(const float worldX, const float worldY, const float radius,
                                       const std::optional<uint8_t> collisionMask) const noexcept {
  if (!is_loaded_) {
    return {worldX, worldY};
  }
  const uint8_t mask = collisionMask.value_or(default_solid_mask_);
  octarine::tilemap::ChunkTileQueryCache tileCache(
      project_data_.chunkGridWidth, project_data_.chunkGridHeight,
      [this](const int32_t cx, const int32_t cy) noexcept { return GetChunkTemplate(cx, cy); });
  return ResolveCircleVsTilemap(worldX, worldY, radius, project_data_.tileSize, mask, tileCache);
}

glm::vec2 TilemapSystem::ResolveAABB(const float worldX, const float worldY, const float width, const float height,
                                     const std::optional<uint8_t> collisionMask) const noexcept {
  if (!is_loaded_) {
    return {worldX, worldY};
  }
  const uint8_t mask = collisionMask.value_or(default_solid_mask_);
  octarine::tilemap::ChunkTileQueryCache tileCache(
      project_data_.chunkGridWidth, project_data_.chunkGridHeight,
      [this](const int32_t cx, const int32_t cy) noexcept { return GetChunkTemplate(cx, cy); });
  return ResolveAABBVsTilemap(worldX, worldY, width, height, project_data_.tileSize, mask, tileCache);
}

namespace {
template <typename Fn>
void ForEachProjectTemplate(octarine::tilemap::TilemapData& data, const Fn& fn) {
  for (auto& tmpl : data.templates) fn(tmpl);
  for (auto& [_, vars] : data.templateVariants) {
    for (auto& var : vars) fn(var);
  }
  fn(data.borderTemplate);
}
}  // namespace

void TilemapSystem::ApplyStaticLayerMaterials() {
  if (static_layer_materials_.empty()) return;
  ForEachProjectTemplate(project_data_, [&](octarine::tilemap::ChunkTemplate& tmpl) {
    for (auto& layer : tmpl.staticLayers) {
      if (const auto it = static_layer_materials_.find(layer.layerName); it != static_layer_materials_.end()) {
        layer.materialId = it->second;
      }
    }
  });
}

bool TilemapSystem::SetStaticLayerMaterial(const std::string_view layerName, const std::uint8_t materialId) {
  if (layerName.empty()) return false;
  if (const auto it = static_layer_materials_.find(layerName); it != static_layer_materials_.end()) {
    it->second = materialId;
  } else {
    static_layer_materials_.emplace(std::string(layerName), materialId);
  }
  bool matched = false;
  ForEachProjectTemplate(project_data_, [&](octarine::tilemap::ChunkTemplate& tmpl) {
    for (auto& layer : tmpl.staticLayers) {
      if (layer.layerName == layerName) {
        layer.materialId = materialId;
        matched = true;
      }
    }
  });
  return matched;
}

std::uint8_t TilemapSystem::GetStaticLayerMaterial(const std::string_view layerName) const noexcept {
  const auto it = static_layer_materials_.find(layerName);
  return (it != static_layer_materials_.end()) ? it->second : 0U;
}

void TilemapSystem::ClearMaterials() noexcept {
  ysort_material_id_ = 0U;
  static_layer_materials_.clear();
  ForEachProjectTemplate(project_data_, [](octarine::tilemap::ChunkTemplate& tmpl) {
    for (auto& layer : tmpl.staticLayers) {
      layer.materialId = 0U;
    }
  });
}

namespace {

[[nodiscard]] std::size_t EstimateChunkTemplateBytes(
    const octarine::tilemap::ChunkTemplate& tmpl,
    std::unordered_set<const octarine::tilemap::TileLayerGeometry*>& seenGeom) {
  std::size_t bytes = sizeof(octarine::tilemap::ChunkTemplate);
  bytes += tmpl.staticLayers.capacity() * sizeof(octarine::tilemap::TileLayerMesh);
  for (const auto& layer : tmpl.staticLayers) {
    if (const auto* geom = layer.GeometryIdentity(); geom != nullptr && seenGeom.insert(geom).second) {
      bytes += sizeof(octarine::tilemap::TileLayerGeometry);
      bytes += layer.Vertices().capacity() * sizeof(SDL_Vertex);
      bytes += layer.Indices().capacity() * sizeof(int);
    }
  }
  bytes += tmpl.ysortTiles.capacity() * sizeof(octarine::tilemap::YSortTileCmd);
  bytes += tmpl.propSpawns.capacity() * sizeof(octarine::tilemap::PropSpawnDesc);
  return bytes;
}

[[nodiscard]] std::size_t EstimateTilemapDataBytes(
    const octarine::tilemap::TilemapData& data,
    std::unordered_set<const octarine::tilemap::TileLayerGeometry*>& seenGeom) {
  std::size_t bytes = 0U;
  for (const auto& tmpl : data.templates) {
    bytes += EstimateChunkTemplateBytes(tmpl, seenGeom);
  }
  for (const auto& pal : data.paletteTemplates) {
    bytes += EstimateChunkTemplateBytes(pal, seenGeom);
  }
  for (const auto& [_, variants] : data.templateVariants) {
    for (const auto& var : variants) {
      bytes += EstimateChunkTemplateBytes(var, seenGeom);
    }
  }
  bytes += EstimateChunkTemplateBytes(data.borderTemplate, seenGeom);
  return bytes;
}

[[nodiscard]] std::size_t EstimateActiveChunkBytes(const octarine::tilemap::ActiveChunk& chunk) noexcept {
  std::size_t bytes = sizeof(octarine::tilemap::ActiveChunk);
  bytes += chunk.layerScreenVertices.capacity() * sizeof(std::vector<SDL_Vertex>);
  for (const auto& verts : chunk.layerScreenVertices) {
    bytes += verts.capacity() * sizeof(SDL_Vertex);
  }
  bytes += chunk.spawnedProps.capacity() * sizeof(Entity);
  return bytes;
}

}  // namespace

octarine::tilemap::TilemapMemoryEstimate TilemapSystem::GetEstimatedMemoryBytes() const {
  octarine::tilemap::TilemapMemoryEstimate est{};
  std::unordered_set<const octarine::tilemap::TileLayerGeometry*> seenGeom;

  if (is_loaded_) {
    est.activeAndVariantMeshBytes += EstimateTilemapDataBytes(project_data_, seenGeom);
  }
  for (const auto& [_, chunk] : active_chunks_) {
    est.activeAndVariantMeshBytes += EstimateActiveChunkBytes(chunk);
  }
  for (const auto& pooledNode : chunk_pool_) {
    if (!pooledNode.empty()) {
      est.activeAndVariantMeshBytes += EstimateActiveChunkBytes(pooledNode.mapped());
    }
  }

  for (const auto& entry : parsed_cache_) {
    est.parsedCacheBytes += sizeof(ParsedCacheEntry);
    est.parsedCacheBytes += EstimateTilemapDataBytes(entry.data, seenGeom);
  }

  return est;
}

void TilemapRenderSystem::operator()(const ContextFacade& ctx) const {
  auto* registry = ctx.GetRegistry();
  if (auto* tilemap = registry->TryGet<TilemapSystem>()) {
    tilemap->Tick(registry);
  }
}
