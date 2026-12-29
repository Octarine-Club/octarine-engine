#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include "Tilemap/ChunkTemplate.h"
#include "Tilemap/TilemapBuilder.h"

class AssetManager;

namespace octarine::tilemap {

struct TilesetAtlasMetadata {
  std::string assetId{};
  std::string atlasId{};
  SDL_FRect atlasSlice{0.0f, 0.0f, 0.0f, 0.0f};
};

struct TextureDimensions {
  float width = 0.0f;
  float height = 0.0f;
};

using TilesetAtlasResolverFn =
    std::function<std::optional<TilesetAtlasMetadata>(const std::string& assetId, const std::string& rawRelPath)>;
using TilesetDimensionsLookupFn =
    std::function<std::optional<TextureDimensions>(const std::string& assetId, const std::string& atlasId)>;

class LdtkParser {
 public:
  // Probes PNG IHDR width/height directly from an in-memory byte buffer.
  [[nodiscard]] static bool ProbePngHeaderSize(const uint8_t* data, size_t size, float& outWidth,
                                               float& outHeight) noexcept;

  // Resolves tileset atlas slice and atlas texture dimensions using pure-CPU callbacks.
  // Returns true if atlas metadata and positive atlas dimensions were applied to `desc`.
  static bool ResolveTilesetAtlasMetadata(TilesetDesc& desc, const std::string& rawRel,
                                          const TilesetAtlasResolverFn& atlasLookup,
                                          const TilesetDimensionsLookupFn& dimensionsLookup);

  // Resolves tileset atlas metadata against an AssetManager catalog, optionally overriding live
  // SDL_Texture / PNG dimension lookup via `dimensionsLookup` (defaults to SDL_GetTextureSize + PNG probe).
  static bool ResolveTilesetAtlasMetadata(TilesetDesc& desc, const std::string& rawRel,
                                          const AssetManager* assetManager,
                                          const TilesetDimensionsLookupFn& dimensionsLookup = {});

  // Parses an LDtk JSON string directly into TilemapData.
  // `ldtkDirRelPath` is the project-relative directory containing the .ldtk file (used to resolve tileset relPaths).
  // Optional `atlasLookup` and `dimensionsLookup` enable pure-CPU resolution of packed tileset atlas metadata.
  [[nodiscard]] static std::optional<TilemapData> ParseFromJsonString(
      const std::string& jsonText, const std::string& ldtkDirRelPath = "", const TilemapParseOptions& options = {},
      const TilesetAtlasResolverFn& atlasLookup = {}, const TilesetDimensionsLookupFn& dimensionsLookup = {});

  // Reads an .ldtk file via SDL/AssetManager (supporting both loose files and asset_bundle.pak) and parses it.
  [[nodiscard]] static std::optional<TilemapData> ParseFromFile(const std::string& ldtkPath,
                                                                const AssetManager* assetManager = nullptr,
                                                                const TilemapParseOptions& options = {});
};

}  // namespace octarine::tilemap
