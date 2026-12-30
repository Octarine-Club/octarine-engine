#pragma once

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <glm/glm.hpp>
#include <limits>
#include <map>
#include <sol/sol.hpp>
#include <string>
#include <unordered_map>
#include <vector>

#include "ECS/Entity.h"
#include "General/FileWatcher.h"
#include "Tilemap/ChunkTemplate.h"
#include "Tilemap/TilemapCollision.h"
#include "Tilemap/TilemapLoader.h"

class AssetManager;
class ContextFacade;
class Registry;
class RenderQueue;

namespace octarine::tilemap {

struct ActiveChunk {
  int32_t chunkX = 0;
  int32_t chunkY = 0;
  const ChunkTemplate* templatePtr = nullptr;
  // Per-static-layer screen-transformed vertex buffers fed to SDL_RenderGeometry.
  std::vector<std::vector<SDL_Vertex>> layerScreenVertices{};
  // Cached camera/render-scale state for which layerScreenVertices were last snapped.
  double snappedCamX = 0.0;
  double snappedCamY = 0.0;
  double snappedZoom = 0.0;
  float snappedScaleX = 0.0F;
  float snappedScaleY = 0.0F;
  bool hasSnappedVertices = false;
  // Entities spawned from the chunk's Entities layer while resident.
  std::vector<Entity> spawnedProps{};
};

struct TilemapLoadOptions {
  StitchMode stitchMode = StitchMode::Toroidal;
  uint32_t seed = 1337u;
  int32_t loadRadius = 1;    // 1 => 3x3 inner load window
  int32_t unloadRadius = 2;  // 2 => 5x5 outer hysteresis unload window
  unsigned int ysortLayer = 3u;
  float tileScale =
      1.0f;  // World-space multiplier applied to tile/chunk dimensions (e.g. 2.0f => 16px tiles become 32px in world)
  int32_t variantCount = 1;  // > 1 generates randomized prop/decal variants per template at load time
  std::string formatHint{};  // Optional format id override (e.g. "ldtk"); empty auto-detects by extension
  TilemapParseOptions parseOptions{};
  uint8_t defaultSolidMask = kTileMaskGroundBlocked;
  uint8_t defaultRaycastMask = kTileMaskProjectileBlocked;
};

struct ConsumedPropMask {
  std::array<uint64_t, 4> words{};

  [[nodiscard]] constexpr bool Test(const uint32_t index) const noexcept {
    if (index >= 256u) return false;
    return (words[index / 64u] & (1ULL << (index % 64u))) != 0ULL;
  }

  constexpr void Set(const uint32_t index) noexcept {
    if (index < 256u) {
      words[index / 64u] |= (1ULL << (index % 64u));
    }
  }
};

struct TilemapMemoryEstimate {
  std::size_t parsedCacheBytes = 0U;
  std::size_t activeAndVariantMeshBytes = 0U;

  [[nodiscard]] std::size_t TotalBytes() const noexcept { return parsedCacheBytes + activeAndVariantMeshBytes; }
};

// Snap a physical render-target pixel coordinate back to logical scene coordinates.
[[nodiscard]] float SnapTargetPixelToLogical(double targetPx, float safeScale) noexcept;
void ComputeSnappedLogicalQuadBounds(double worldStart, double worldSize, double camCoord, double zoom,
                                     float renderScale, float& outMin, float& outMax) noexcept;

}  // namespace octarine::tilemap

class TilemapSystem {
 public:
  TilemapSystem() = default;
  ~TilemapSystem() = default;

  TilemapSystem(const TilemapSystem&) = delete;
  TilemapSystem& operator=(const TilemapSystem&) = delete;
  TilemapSystem(TilemapSystem&&) noexcept = default;
  TilemapSystem& operator=(TilemapSystem&&) noexcept = default;

  // Loads a tilemap file from disk or AssetPak via TilemapLoaderRegistry and initializes the active chunk window.
  bool Load(Registry& registry, const std::string& path, const octarine::tilemap::TilemapLoadOptions& options = {});

  // Loads directly from an in-memory tilemap string via TilemapLoaderRegistry (defaults to "ldtk" when formatHint is
  // empty).
  bool LoadFromJsonString(Registry& registry, const std::string& jsonText,
                          const octarine::tilemap::TilemapLoadOptions& options = {},
                          const std::string& baseDirRelPath = "");

  // Loads directly from an in-memory TilemapData structure (used by procedural builders and tilemap.load_data).
  bool LoadFromData(Registry& registry, octarine::tilemap::TilemapData data,
                    const octarine::tilemap::TilemapLoadOptions& options = {},
                    const std::string& sourceLabel = "<data>");

  // Unloads all active chunks, despawning/parking resident props, and clears the loaded project.
  void Unload(Registry& registry);

  // Re-parses the currently loaded tilemap file and rebuilds active chunk meshes in-place.
  bool Reload(Registry& registry);

  // Polls FileWatcher for tilemap file timestamp changes and triggers Reload() when modified on disk.
  bool PollHotReload(Registry& registry, float deltaTime, float pollIntervalSeconds = 0.25f);

  // Per-frame update & render queue submission.
  void Tick(Registry* registry);

  // Updates the active sliding window around (centerChunkX, centerChunkY) with hysteresis.
  void UpdateActiveWindow(Registry& registry, int32_t centerChunkX, int32_t centerChunkY);

  // Stitching & configuration mutators.
  void SetStitchMode(Registry& registry, octarine::tilemap::StitchMode mode, uint32_t seed);
  void SetWindowRadii(int32_t loadRadius, int32_t unloadRadius);
  void SetYSortLayer(unsigned int layer) noexcept { ysort_layer_ = layer; }
  void SetYSortMaterial(std::uint8_t materialId) noexcept { ysort_material_id_ = materialId; }
  [[nodiscard]] std::uint8_t GetYSortMaterial() const noexcept { return ysort_material_id_; }
  bool SetStaticLayerMaterial(std::string_view layerName, std::uint8_t materialId);
  [[nodiscard]] std::uint8_t GetStaticLayerMaterial(std::string_view layerName) const noexcept;
  void ClearMaterials() noexcept;
  void SetPropSpawner(sol::protected_function callback);
  void ClearPropSpawner();
  void SetOnReload(sol::protected_function callback);
  void ClearOnReload();
  void ClearParseCache();
  void SetVariantGenerator(octarine::tilemap::VariantGeneratorFn generator);
  void ClearVariantGenerator();
  bool SetChunkOverride(Registry& registry, int32_t chunkX, int32_t chunkY, const std::string& templateId);
  void ClearChunkOverrides(Registry& registry);
  [[nodiscard]] std::string GetChunkTemplateId(int32_t chunkX, int32_t chunkY) const;
  [[nodiscard]] const octarine::tilemap::ChunkTemplate* FindTemplateById(const std::string& templateId) const noexcept;

  // Consumed prop tracking per (chunkX, chunkY) coordinate.
  void MarkPropConsumed(int32_t chunkX, int32_t chunkY, uint32_t propIndex);
  [[nodiscard]] bool IsPropConsumed(int32_t chunkX, int32_t chunkY, uint32_t propIndex) const noexcept;
  void ClearConsumedProps() noexcept { consumed_props_.clear(); }

  void SetDefaultMasks(const uint8_t solidMask, const uint8_t raycastMask) noexcept {
    default_solid_mask_ = solidMask;
    default_raycast_mask_ = raycastMask;
  }
  [[nodiscard]] uint8_t GetDefaultSolidMask() const noexcept { return default_solid_mask_; }
  [[nodiscard]] uint8_t GetDefaultRaycastMask() const noexcept { return default_raycast_mask_; }

  // O(1) spatial & collision queries (seamlessly support negative coordinates across (0, 0)).
  [[nodiscard]] const octarine::tilemap::ChunkTemplate* GetChunkTemplate(int32_t chunkX, int32_t chunkY) const noexcept;
  [[nodiscard]] uint8_t GetTileByGlobalCoord(int32_t globalTx, int32_t globalTy) const noexcept;
  [[nodiscard]] uint8_t GetTileAt(float worldX, float worldY) const noexcept;
  [[nodiscard]] bool IsSolidAt(float worldX, float worldY,
                               std::optional<uint8_t> collisionMask = std::nullopt) const noexcept;
  [[nodiscard]] octarine::tilemap::TileRaycastHit Raycast(
      float x0, float y0, float x1, float y1, std::optional<uint8_t> collisionMask = std::nullopt) const noexcept;
  [[nodiscard]] glm::vec2 ResolveCircle(float worldX, float worldY, float radius,
                                        std::optional<uint8_t> collisionMask = std::nullopt) const noexcept;
  [[nodiscard]] glm::vec2 ResolveAABB(float worldX, float worldY, float width, float height,
                                      std::optional<uint8_t> collisionMask = std::nullopt) const noexcept;

  // Inspection & debug overlay state.
  [[nodiscard]] bool IsLoaded() const noexcept { return is_loaded_; }
  [[nodiscard]] const std::string& GetLoadedPath() const noexcept { return loaded_path_; }
  [[nodiscard]] octarine::tilemap::StitchMode GetStitchMode() const noexcept { return stitch_mode_; }
  [[nodiscard]] uint32_t GetSeed() const noexcept { return seed_; }
  [[nodiscard]] int32_t GetLoadRadius() const noexcept { return load_radius_; }
  [[nodiscard]] int32_t GetUnloadRadius() const noexcept { return unload_radius_; }
  [[nodiscard]] unsigned int GetYSortLayer() const noexcept { return ysort_layer_; }
  [[nodiscard]] float GetTileScale() const noexcept { return tile_scale_; }
  [[nodiscard]] int32_t GetTileSize() const noexcept { return project_data_.tileSize; }
  [[nodiscard]] int32_t GetChunkGridWidth() const noexcept { return project_data_.chunkGridWidth; }
  [[nodiscard]] int32_t GetChunkGridHeight() const noexcept { return project_data_.chunkGridHeight; }
  [[nodiscard]] int32_t GetChunkPixelWidth() const noexcept {
    const int64_t prod =
        static_cast<int64_t>(project_data_.chunkGridWidth) * static_cast<int64_t>(project_data_.tileSize);
    return static_cast<int32_t>(std::clamp<int64_t>(prod, 0, std::numeric_limits<int32_t>::max()));
  }
  [[nodiscard]] int32_t GetChunkPixelHeight() const noexcept {
    const int64_t prod =
        static_cast<int64_t>(project_data_.chunkGridHeight) * static_cast<int64_t>(project_data_.tileSize);
    return static_cast<int32_t>(std::clamp<int64_t>(prod, 0, std::numeric_limits<int32_t>::max()));
  }
  [[nodiscard]] size_t GetActiveChunkCount() const noexcept { return active_chunks_.size(); }
  [[nodiscard]] size_t GetPooledChunkCount() const noexcept { return chunk_pool_.size(); }
  [[nodiscard]] uint64_t GetChunkPoolReuseCount() const noexcept { return chunk_pool_reuses_; }
  [[nodiscard]] size_t GetTemplateCount() const noexcept { return project_data_.templates.size(); }
  [[nodiscard]] int32_t GetCameraChunkX() const noexcept { return camera_chunk_x_; }
  [[nodiscard]] int32_t GetCameraChunkY() const noexcept { return camera_chunk_y_; }
  [[nodiscard]] uint64_t GetHotReloadCount() const noexcept { return hot_reload_count_; }
  [[nodiscard]] uint64_t GetMapRevision() const noexcept { return map_revision_; }
  [[nodiscard]] uint64_t GetParseCacheHitCount() const noexcept { return parse_cache_hits_; }
  [[nodiscard]] uint64_t GetParseCacheMissCount() const noexcept { return parse_cache_misses_; }
  [[nodiscard]] const std::unordered_map<int64_t, octarine::tilemap::ActiveChunk>& GetActiveChunks() const noexcept {
    return active_chunks_;
  }
  [[nodiscard]] const octarine::tilemap::TilemapData& GetTilemapData() const noexcept { return project_data_; }
  [[nodiscard]] const octarine::tilemap::TilemapData& GetProjectData() const noexcept { return project_data_; }
  // Pull-based estimated memory split between parsed_cache_ and active/variant tilemap meshes.
  [[nodiscard]] octarine::tilemap::TilemapMemoryEstimate GetEstimatedMemoryBytes() const;

  void SetShowChunkBounds(const bool show) noexcept { show_chunk_bounds_ = show; }
  [[nodiscard]] bool GetShowChunkBounds() const noexcept { return show_chunk_bounds_; }
  void SetShowCollisionOverlay(const bool show) noexcept { show_collision_overlay_ = show; }
  [[nodiscard]] bool GetShowCollisionOverlay() const noexcept { return show_collision_overlay_; }

 private:
  struct ParsedFileStamp {
    std::string path{};
    std::uintmax_t fileSize = 0;
    std::filesystem::file_time_type mtime{};
    bool operator==(const ParsedFileStamp&) const = default;
  };

  struct ParsedCacheEntry {
    std::string cacheKey{};
    std::string formatHint{};
    octarine::tilemap::TilemapParseOptions parseOptions{};
    bool fromPak = false;
    std::vector<ParsedFileStamp> stamps{};
    octarine::tilemap::TilemapData data{};
  };

  using ActiveChunkMap = std::unordered_map<int64_t, octarine::tilemap::ActiveChunk>;
  static constexpr size_t kMaxParsedCacheEntries = 4;
  static constexpr size_t kMaxChunkPoolSize = 32;

  [[nodiscard]] std::optional<octarine::tilemap::TilemapData> TryTakeParsedCache(
      const std::string& cacheKey, const std::string& formatHint,
      const octarine::tilemap::TilemapParseOptions& parseOptions, bool fromPak);
  void StoreParsedCache(const std::string& cacheKey, const std::string& fullPath, const std::string& formatHint,
                        const octarine::tilemap::TilemapParseOptions& parseOptions, bool fromPak,
                        const octarine::tilemap::TilemapData& parsed);
  void TrackWatchedFiles();
  void InvokeOnReloadCallback();

  bool LoadFromDataInternal(Registry& registry, octarine::tilemap::TilemapData data,
                            const octarine::tilemap::TilemapLoadOptions& options, const std::string& sourceLabel,
                            bool preSlicedForAtlas);
  void RebuildTemplateLookupCaches();
  void ApplyStaticLayerMaterials();
  [[nodiscard]] const octarine::tilemap::ChunkTemplate* ResolveVariantForChunk(
      const octarine::tilemap::ChunkTemplate* baseTmpl, int32_t chunkX, int32_t chunkY) const noexcept;
  void InvokeVariantGenerator(octarine::tilemap::TilemapData& data, int32_t variantCount, uint32_t seed) const;
  void EnsureTilesetTexturesLoaded(Registry& registry, bool preSlicedForAtlas);
  void RefreshTemplateTextureCache(AssetManager* assetManager);
  [[nodiscard]] SDL_Texture* ResolveTilesetTexture(AssetManager* assetManager, const std::string& assetId) const;
  void LoadChunk(Registry& registry, int32_t chunkX, int32_t chunkY);
  void UnloadChunk(Registry& registry, octarine::tilemap::ActiveChunk& chunk);
  void DespawnAllChunkProps(Registry& registry);
  ActiveChunkMap::iterator EvictActiveChunk(Registry& registry, ActiveChunkMap::iterator it, size_t maxPool);
  void RecycleActiveChunkNode(ActiveChunkMap::node_type node);
  void RecycleAllActiveChunks(Registry& registry);
  void ClearChunkPool() noexcept;
  [[nodiscard]] size_t MaxChunkPoolSize() const noexcept;
  void SpawnChunkProps(Registry& registry, octarine::tilemap::ActiveChunk& chunk) const;
  void SubmitChunkRenderCommands(Registry& registry, RenderQueue& renderQueue, AssetManager* assetManager, float camX,
                                 float camY, float viewW, float viewH, float zoom);
  void SubmitDebugOverlays(RenderQueue& renderQueue, float camX, float camY, float zoom) const;

  bool is_loaded_ = false;
  std::string loaded_path_{};
  std::string loaded_full_path_{};
  std::string loaded_format_hint_{};
  octarine::tilemap::TilemapData project_data_{};
  uint64_t cached_texture_gen_ = 0;
  octarine::tilemap::StitchMode stitch_mode_ = octarine::tilemap::StitchMode::Toroidal;
  uint32_t seed_ = 1337u;
  int32_t load_radius_ = 1;
  int32_t unload_radius_ = 2;
  unsigned int ysort_layer_ = 3u;
  std::uint8_t ysort_material_id_ = 0;
  float tile_scale_ = 1.0f;
  int32_t variant_count_ = 1;
  int32_t camera_chunk_x_ = 0;
  int32_t camera_chunk_y_ = 0;

  ActiveChunkMap active_chunks_{};
  std::vector<ActiveChunkMap::node_type> chunk_pool_{};
  std::unordered_map<int64_t, std::string> chunk_overrides_{};
  std::unordered_map<int64_t, const octarine::tilemap::ChunkTemplate*> resolved_overrides_{};
  std::unordered_map<std::string, const octarine::tilemap::ChunkTemplate*> template_by_id_{};
  std::map<std::string, std::uint8_t, std::less<>> static_layer_materials_{};
  std::unordered_map<int64_t, octarine::tilemap::ConsumedPropMask> consumed_props_{};
  std::vector<std::string> acquired_tileset_ids_{};
  sol::protected_function prop_spawner_{};
  sol::protected_function on_reload_callback_{};
  octarine::tilemap::VariantGeneratorFn variant_generator_{};
  std::vector<ParsedCacheEntry> parsed_cache_{};
  uint64_t parse_cache_hits_ = 0;
  uint64_t parse_cache_misses_ = 0;
  uint64_t chunk_pool_reuses_ = 0;

  octarine::tilemap::TilemapParseOptions loaded_parse_options_{};
  uint8_t default_solid_mask_ = octarine::tilemap::kTileMaskGroundBlocked;
  uint8_t default_raycast_mask_ = octarine::tilemap::kTileMaskProjectileBlocked;

  FileWatcher file_watcher_{};
  float hot_reload_accum_ = 0.0f;
  uint64_t hot_reload_count_ = 0;
  uint64_t map_revision_ = 0;

  bool show_chunk_bounds_ = false;
  bool show_collision_overlay_ = false;
};

// Lightweight ECS BulkSystem wrapper that ticks the Registry's TilemapSystem singleton each frame.
class TilemapRenderSystem {
 public:
  void operator()(const ContextFacade& ctx) const;
};
