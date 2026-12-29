#pragma once

#include <SDL3/SDL.h>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace octarine::tilemap {

enum class TileCollision : uint8_t {
  Empty = 0,
  Channel1 = 1,
  Channel2 = 2,
  Channel3 = 3,
  Channel4 = 4,
  Channel5 = 5,
  Channel6 = 6,
  Channel7 = 7,

  // Semantic aliases for built-in conventions
  Solid = Channel1,
  Chasm = Channel2,
  Hazard = Channel3,
  Surface = Channel4,
  Wall = Channel5,
};

constexpr uint8_t kTileEmpty = static_cast<uint8_t>(TileCollision::Empty);
constexpr uint8_t kTileChannel1 = static_cast<uint8_t>(TileCollision::Channel1);
constexpr uint8_t kTileChannel2 = static_cast<uint8_t>(TileCollision::Channel2);
constexpr uint8_t kTileChannel3 = static_cast<uint8_t>(TileCollision::Channel3);
constexpr uint8_t kTileChannel4 = static_cast<uint8_t>(TileCollision::Channel4);
constexpr uint8_t kTileChannel5 = static_cast<uint8_t>(TileCollision::Channel5);
constexpr uint8_t kTileChannel6 = static_cast<uint8_t>(TileCollision::Channel6);
constexpr uint8_t kTileChannel7 = static_cast<uint8_t>(TileCollision::Channel7);

// Semantic aliases for built-in conventions
constexpr uint8_t kTileSolid = static_cast<uint8_t>(TileCollision::Solid);
constexpr uint8_t kTileChasm = static_cast<uint8_t>(TileCollision::Chasm);
constexpr uint8_t kTileHazard = static_cast<uint8_t>(TileCollision::Hazard);
constexpr uint8_t kTileSurface = static_cast<uint8_t>(TileCollision::Surface);
constexpr uint8_t kTileWall = static_cast<uint8_t>(TileCollision::Wall);

constexpr uint8_t kTileMaskEmpty = static_cast<uint8_t>(1u << kTileEmpty);
constexpr uint8_t kTileMaskChannel1 = static_cast<uint8_t>(1u << kTileChannel1);
constexpr uint8_t kTileMaskChannel2 = static_cast<uint8_t>(1u << kTileChannel2);
constexpr uint8_t kTileMaskChannel3 = static_cast<uint8_t>(1u << kTileChannel3);
constexpr uint8_t kTileMaskChannel4 = static_cast<uint8_t>(1u << kTileChannel4);
constexpr uint8_t kTileMaskChannel5 = static_cast<uint8_t>(1u << kTileChannel5);
constexpr uint8_t kTileMaskChannel6 = static_cast<uint8_t>(1u << kTileChannel6);
constexpr uint8_t kTileMaskChannel7 = static_cast<uint8_t>(1u << kTileChannel7);

constexpr uint8_t kTileMaskSolid = kTileMaskChannel1;
constexpr uint8_t kTileMaskChasm = kTileMaskChannel2;
constexpr uint8_t kTileMaskHazard = kTileMaskChannel3;
constexpr uint8_t kTileMaskSurface = kTileMaskChannel4;
constexpr uint8_t kTileMaskWall = kTileMaskChannel5;
constexpr uint8_t kTileMaskGroundBlocked =
    static_cast<uint8_t>(static_cast<unsigned int>(kTileMaskSolid) | static_cast<unsigned int>(kTileMaskChasm) |
                         static_cast<unsigned int>(kTileMaskWall));
constexpr uint8_t kTileMaskProjectileBlocked =
    static_cast<uint8_t>(static_cast<unsigned int>(kTileMaskSolid) | static_cast<unsigned int>(kTileMaskWall));

struct CollisionLayerRule {
  std::string layerMatch{};
  uint8_t overrideTileValue = 0;  // 0 = preserve cell's raw IntGrid value
  bool operator==(const CollisionLayerRule&) const = default;
};

struct TilemapParseOptions {
  std::vector<CollisionLayerRule> collisionLayerRules{};
  std::vector<std::string> ysortLayerMatches{"ysort"};
  std::vector<std::string> paletteMatches{"palette"};
  uint8_t socketAnchorTileValue = kTileSurface;
  bool sliceMultiChunkLevels = true;
  bool operator==(const TilemapParseOptions&) const = default;
};

constexpr int32_t kDefaultTileSize = 16;
constexpr int32_t kDefaultChunkGridSize = 32;
constexpr int32_t kMaxChunkGridSize = 64;
constexpr size_t kMaxChunkArea = static_cast<size_t>(kMaxChunkGridSize) * static_cast<size_t>(kMaxChunkGridSize);

enum class StitchMode : uint8_t {
  Toroidal = 0,
  ProceduralHash = 1,
  ArenaFixed = 2,
};

struct TileLayerGeometry {
  std::vector<SDL_Vertex> localVertices{};
  std::vector<int> indices{};
};

struct TileLayerMesh {
  std::string layerName{};
  std::string tilesetAssetId{};
  std::string tilesetRelPath{};
  SDL_Texture* cachedTexture = nullptr;
  unsigned int renderLayer = 0;
  float renderDepth = 0.0f;
  std::uint8_t materialId = 0;

  [[nodiscard]] const std::vector<SDL_Vertex>& Vertices() const noexcept {
    return geometry_ ? geometry_->localVertices : EmptyVertices();
  }
  [[nodiscard]] const std::vector<int>& Indices() const noexcept {
    return geometry_ ? geometry_->indices : EmptyIndices();
  }
  [[nodiscard]] std::vector<SDL_Vertex>& MutableVertices() { return EnsureUnique().localVertices; }
  [[nodiscard]] std::vector<int>& MutableIndices() { return EnsureUnique().indices; }
  [[nodiscard]] const TileLayerGeometry* GeometryIdentity() const noexcept { return geometry_.get(); }

 private:
  std::shared_ptr<TileLayerGeometry> geometry_{};

  TileLayerGeometry& EnsureUnique() {
    if (!geometry_) {
      geometry_ = std::make_shared<TileLayerGeometry>();
    } else if (geometry_.use_count() > 1) {
      geometry_ = std::make_shared<TileLayerGeometry>(*geometry_);
    }
    return *geometry_;
  }

  static const std::vector<SDL_Vertex>& EmptyVertices() noexcept {
    static const std::vector<SDL_Vertex> kEmpty;
    return kEmpty;
  }
  static const std::vector<int>& EmptyIndices() noexcept {
    static const std::vector<int> kEmpty;
    return kEmpty;
  }
};

struct YSortTileCmd {
  std::string tilesetAssetId{};
  std::string tilesetRelPath{};
  SDL_Texture* cachedTexture = nullptr;
  SDL_FRect srcRect{};
  float localX = 0.0f;
  float localY = 0.0f;
  float width = 16.0f;
  float height = 16.0f;
  // Shared bottom-most Y offset in chunk-local pixels (supports multi-tile vertical props).
  float sortLocalY = 16.0f;
  SDL_FlipMode flip = SDL_FLIP_NONE;
};

using PropFieldVal = std::variant<int64_t, double, bool, std::string>;

struct PropSpawnDesc {
  std::string identifier{};
  float localX = 0.0f;
  float localY = 0.0f;
  float width = 16.0f;
  float height = 16.0f;
  float pivotX = 0.0f;
  float pivotY = 0.0f;
  uint32_t propIndex = 0;
  std::unordered_map<std::string, PropFieldVal> fields{};
};

struct ChunkTemplate {
  std::string identifier{};
  int32_t gridX = 0;
  int32_t gridY = 0;
  int32_t tileSize = kDefaultTileSize;
  int32_t gridWidth = kDefaultChunkGridSize;
  int32_t gridHeight = kDefaultChunkGridSize;
  float weight = 1.0f;
  bool isBorder = false;
  bool isPalette = false;
  std::string biome{};
  std::string edgeNorth{};
  std::string edgeEast{};
  std::string edgeSouth{};
  std::string edgeWest{};
  std::unordered_map<std::string, PropFieldVal> fields{};

  std::vector<TileLayerMesh> staticLayers{};
  std::vector<YSortTileCmd> ysortTiles{};
  std::array<uint8_t, kMaxChunkArea> collisions{};
  std::vector<PropSpawnDesc> propSpawns{};
  const std::vector<ChunkTemplate>* cachedVariants = nullptr;

  [[nodiscard]] bool HasEdgeSockets() const noexcept {
    return !edgeNorth.empty() || !edgeEast.empty() || !edgeSouth.empty() || !edgeWest.empty();
  }

  [[nodiscard]] static bool IsOpenSocketTag(const std::string& s) noexcept {
    if (s.empty() || s == "*") {
      return true;
    }
    auto startsWithCaseInsensitive = [](const std::string& str, const char* prefix, const size_t len) noexcept {
      if (str.size() < len) return false;
      for (size_t i = 0; i < len; ++i) {
        const char c = (str[i] >= 'A' && str[i] <= 'Z') ? static_cast<char>(str[i] + ('a' - 'A')) : str[i];
        if (c != prefix[i]) return false;
      }
      return true;
    };
    return startsWithCaseInsensitive(s, "open", 4) || startsWithCaseInsensitive(s, "none", 4) ||
           startsWithCaseInsensitive(s, "any", 3);
  }

  // Returns true when all four edge sockets are unset or tagged with an unconstrained prefix ("open*", "none*",
  // "any*", "*"), making the template safe for neighbor-independent procedural hash placement.
  [[nodiscard]] bool IsUnconstrainedSocketTemplate() const noexcept {
    return IsOpenSocketTag(edgeNorth) && IsOpenSocketTag(edgeEast) && IsOpenSocketTag(edgeSouth) &&
           IsOpenSocketTag(edgeWest);
  }

  [[nodiscard]] constexpr uint8_t GetCollisionLocal(const int32_t localTx, const int32_t localTy) const noexcept {
    if (localTx < 0 || localTx >= gridWidth || localTy < 0 || localTy >= gridHeight) {
      return kTileEmpty;
    }
    const auto idx = static_cast<size_t>(localTy) * static_cast<size_t>(gridWidth) + static_cast<size_t>(localTx);
    return idx < kMaxChunkArea ? collisions[idx] : static_cast<uint8_t>(kTileEmpty);
  }

  static ChunkTemplate CreateSolidBorder(const int32_t tileSize = kDefaultTileSize,
                                         const int32_t gridW = kDefaultChunkGridSize,
                                         const int32_t gridH = kDefaultChunkGridSize) {
    ChunkTemplate border;
    border.identifier = "__SynthesizedSolidBorder";
    border.tileSize = tileSize;
    border.gridWidth = gridW;
    border.gridHeight = gridH;
    border.weight = 0.0f;
    border.isBorder = true;
    border.collisions.fill(kTileSolid);
    return border;
  }
};

struct TilemapData {
  std::string sourceFormat{"custom"};
  int32_t tileSize = kDefaultTileSize;
  int32_t chunkGridWidth = kDefaultChunkGridSize;
  int32_t chunkGridHeight = kDefaultChunkGridSize;
  int32_t gridCols = 1;
  int32_t gridRows = 1;
  std::vector<ChunkTemplate> templates{};
  std::vector<ChunkTemplate> paletteTemplates{};
  std::unordered_map<std::string, std::vector<ChunkTemplate>> templateVariants{};
  ChunkTemplate borderTemplate = ChunkTemplate::CreateSolidBorder();
  // Pairs of (tilesetAssetId, resolvedRelativePath) discovered in the tilemap source.
  std::vector<std::pair<std::string, std::string>> tilesetAssets{};
  // External dependency file paths (e.g. LDtk .ldtkl level files) discovered during parse.
  std::vector<std::string> dependencyPaths{};
};

using LdtkProjectData = TilemapData;

}  // namespace octarine::tilemap
