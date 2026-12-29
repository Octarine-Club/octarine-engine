#pragma once

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Tilemap/ChunkTemplate.h"

namespace octarine::tilemap {

struct TilesetDesc {
  std::string assetId{};
  std::string relPath{};
  float textureWidth = 256.0f;
  float textureHeight = 256.0f;
  int32_t tileGridSize = kDefaultTileSize;
  // Optional sub-rectangle within a packed atlas texture; when w > 0 && h > 0, tile source
  // coordinates are offset by (atlasSlice.x, atlasSlice.y) against the atlas texture dimensions.
  SDL_FRect atlasSlice{0.0f, 0.0f, 0.0f, 0.0f};
};

struct TileQuadDesc {
  float localX = 0.0f;
  float localY = 0.0f;
  float srcX = 0.0f;
  float srcY = 0.0f;
  float size = static_cast<float>(kDefaultTileSize);
  float alpha = 1.0f;
  bool flipX = false;
  bool flipY = false;
};

class TilemapBuilder {
 public:
  // UV inset prevents subpixel float/FP16 sampling from stepping into adjacent spacing gutters.
  static constexpr float kUvInsetPx = 0.025f;

  [[nodiscard]] static bool IsPaletteTemplateName(const std::string& identifier) noexcept {
    if (identifier == "Chunk_Palette" || identifier == "Palette" || identifier == "__Palette") {
      return true;
    }
    constexpr std::string_view kNeedle = "palette";
    const auto it = std::search(identifier.begin(), identifier.end(), kNeedle.begin(), kNeedle.end(),
                                [](const char c1, const char c2) noexcept {
                                  const char lowered =
                                      (c1 >= 'A' && c1 <= 'Z') ? static_cast<char>(c1 + ('a' - 'A')) : c1;
                                  return lowered == c2;
                                });
    return it != identifier.end();
  }

  static void ReserveLayerMesh(TileLayerMesh& mesh, const size_t additionalTileCount) {
    auto& verts = mesh.MutableVertices();
    auto& indices = mesh.MutableIndices();
    verts.reserve(verts.size() + additionalTileCount * 4u);
    indices.reserve(indices.size() + additionalTileCount * 6u);
  }

  static void AppendStaticTileQuad(TileLayerMesh& mesh, const TilesetDesc& ts, const TileQuadDesc& quad) {
    const float texW = std::max(1.0f, ts.textureWidth);
    const float texH = std::max(1.0f, ts.textureHeight);
    const float gridSize = std::max(1.0f, quad.size);
    const float inset = std::min(kUvInsetPx, gridSize * 0.25f);
    const bool hasSlice = (ts.atlasSlice.w > 0.0f && ts.atlasSlice.h > 0.0f);
    const float sliceX = hasSlice ? ts.atlasSlice.x : 0.0f;
    const float sliceY = hasSlice ? ts.atlasSlice.y : 0.0f;

    float u0 = (sliceX + quad.srcX + inset) / texW;
    float v0 = (sliceY + quad.srcY + inset) / texH;
    float u1 = (sliceX + quad.srcX + gridSize - inset) / texW;
    float v1 = (sliceY + quad.srcY + gridSize - inset) / texH;

    if (quad.flipX) {
      std::swap(u0, u1);
    }
    if (quad.flipY) {
      std::swap(v0, v1);
    }

    const float clampedAlpha = std::clamp(quad.alpha, 0.0f, 1.0f);
    const SDL_FColor color{1.0f, 1.0f, 1.0f, clampedAlpha};
    auto& verts = mesh.MutableVertices();
    auto& indices = mesh.MutableIndices();
    const auto baseIdx = static_cast<int>(verts.size());
    verts.push_back(SDL_Vertex{{quad.localX, quad.localY}, color, {u0, v0}});
    verts.push_back(SDL_Vertex{{quad.localX + gridSize, quad.localY}, color, {u1, v0}});
    verts.push_back(SDL_Vertex{{quad.localX + gridSize, quad.localY + gridSize}, color, {u1, v1}});
    verts.push_back(SDL_Vertex{{quad.localX, quad.localY + gridSize}, color, {u0, v1}});

    indices.push_back(baseIdx + 0);
    indices.push_back(baseIdx + 1);
    indices.push_back(baseIdx + 2);
    indices.push_back(baseIdx + 0);
    indices.push_back(baseIdx + 2);
    indices.push_back(baseIdx + 3);
  }

  static void AppendYSortTile(std::vector<YSortTileCmd>& outTiles, const TilesetDesc& ts, const TileQuadDesc& quad) {
    const float gridSize = std::max(1.0f, quad.size);
    const float inset = std::min(kUvInsetPx, gridSize * 0.25f);
    const bool hasSlice = (ts.atlasSlice.w > 0.0f && ts.atlasSlice.h > 0.0f);
    const float sliceX = hasSlice ? ts.atlasSlice.x : 0.0f;
    const float sliceY = hasSlice ? ts.atlasSlice.y : 0.0f;

    YSortTileCmd cmd;
    cmd.tilesetAssetId = ts.assetId;
    cmd.tilesetRelPath = ts.relPath;
    cmd.localX = quad.localX;
    cmd.localY = quad.localY;
    cmd.width = gridSize;
    cmd.height = gridSize;
    cmd.sortLocalY = cmd.localY + gridSize;
    cmd.srcRect = SDL_FRect{sliceX + quad.srcX + inset, sliceY + quad.srcY + inset, gridSize - 2.0f * inset,
                            gridSize - 2.0f * inset};

    unsigned int flipVal = static_cast<unsigned int>(SDL_FLIP_NONE);
    if (quad.flipX) flipVal |= static_cast<unsigned int>(SDL_FLIP_HORIZONTAL);
    if (quad.flipY) flipVal |= static_cast<unsigned int>(SDL_FLIP_VERTICAL);
    cmd.flip = static_cast<SDL_FlipMode>(flipVal);

    outTiles.push_back(std::move(cmd));
  }

  // Remaps standalone-normalized UVs and YSort srcRects on `tmpl` into `atlasSlice` inside a
  // `(atlasTexW, atlasTexH)` packed atlas texture when `LoadFromData` receives un-sliced meshes.
  static void RemapTemplateToAtlasSlice(ChunkTemplate& tmpl, const std::string& assetId, const SDL_FRect& slice,
                                        const float atlasTexW, const float atlasTexH) {
    if (slice.w <= 0.0f || slice.h <= 0.0f || atlasTexW <= 0.0f || atlasTexH <= 0.0f) return;
    for (auto& layer : tmpl.staticLayers) {
      if (layer.tilesetAssetId != assetId) continue;
      for (auto& v : layer.MutableVertices()) {
        v.tex_coord.x = (v.tex_coord.x * slice.w + slice.x) / atlasTexW;
        v.tex_coord.y = (v.tex_coord.y * slice.h + slice.y) / atlasTexH;
      }
    }
    for (auto& ytile : tmpl.ysortTiles) {
      if (ytile.tilesetAssetId != assetId) continue;
      ytile.srcRect.x += slice.x;
      ytile.srcRect.y += slice.y;
    }
  }

  static void GroupVerticalYSortTiles(std::vector<YSortTileCmd>& tiles) {
    if (tiles.size() <= 1u) {
      return;
    }
    std::vector<size_t> order(tiles.size());
    for (size_t i = 0; i < tiles.size(); ++i) {
      order[i] = i;
    }
    std::sort(order.begin(), order.end(), [&](const size_t a, const size_t b) {
      const float ay = std::isfinite(tiles[a].localY) ? tiles[a].localY : -std::numeric_limits<float>::infinity();
      const float by = std::isfinite(tiles[b].localY) ? tiles[b].localY : -std::numeric_limits<float>::infinity();
      if (ay != by) {
        return ay > by;
      }
      const float ax = std::isfinite(tiles[a].localX) ? tiles[a].localX : std::numeric_limits<float>::infinity();
      const float bx = std::isfinite(tiles[b].localX) ? tiles[b].localX : std::numeric_limits<float>::infinity();
      return ax < bx;
    });

    for (const size_t idx : order) {
      auto& upper = tiles[idx];
      const float targetBelowY = upper.localY + upper.height;
      for (const size_t otherIdx : order) {
        const auto& lower = tiles[otherIdx];
        if (std::abs(lower.localX - upper.localX) < 0.1f && std::abs(lower.localY - targetBelowY) < 0.1f) {
          upper.sortLocalY = std::max(upper.sortLocalY, lower.sortLocalY);
          break;
        }
      }
    }
  }

  static bool ExtractPaletteTemplates(TilemapData& data) {
    bool extracted = false;
    for (auto it = data.templates.begin(); it != data.templates.end();) {
      if (it->isPalette || IsPaletteTemplateName(it->identifier)) {
        it->isPalette = true;
        data.paletteTemplates.push_back(std::move(*it));
        it = data.templates.erase(it);
        extracted = true;
      } else {
        ++it;
      }
    }
    return extracted;
  }

  static void RecomputeGridBounds(TilemapData& data) noexcept {
    int32_t maxGridX = 0;
    int32_t maxGridY = 0;
    for (const auto& tmpl : data.templates) {
      maxGridX = std::max(maxGridX, tmpl.gridX);
      maxGridY = std::max(maxGridY, tmpl.gridY);
    }
    data.gridCols = (maxGridX >= std::numeric_limits<int32_t>::max()) ? std::numeric_limits<int32_t>::max()
                                                                      : std::max(1, maxGridX + 1);
    data.gridRows = (maxGridY >= std::numeric_limits<int32_t>::max()) ? std::numeric_limits<int32_t>::max()
                                                                      : std::max(1, maxGridY + 1);
  }

  static void FinalizeTilemapData(TilemapData& data, const bool hasExplicitBorder = false) {
    data.tileSize = std::max(1, data.tileSize);
    data.chunkGridWidth = std::clamp(data.chunkGridWidth, 1, kMaxChunkGridSize);
    data.chunkGridHeight = std::clamp(data.chunkGridHeight, 1, kMaxChunkGridSize);
    ExtractPaletteTemplates(data);
    RecomputeGridBounds(data);

    if (!hasExplicitBorder) {
      data.borderTemplate = ChunkTemplate::CreateSolidBorder(data.tileSize, data.chunkGridWidth, data.chunkGridHeight);
    }
  }

  static void ScaleSingleTemplate(ChunkTemplate& tmpl, const int32_t scaledTileSize, const float exactFactor) {
    tmpl.tileSize = scaledTileSize;
    for (auto& layer : tmpl.staticLayers) {
      for (auto& v : layer.MutableVertices()) {
        v.position.x *= exactFactor;
        v.position.y *= exactFactor;
      }
    }
    for (auto& ytile : tmpl.ysortTiles) {
      ytile.localX *= exactFactor;
      ytile.localY *= exactFactor;
      ytile.width *= exactFactor;
      ytile.height *= exactFactor;
      ytile.sortLocalY *= exactFactor;
    }
    for (auto& prop : tmpl.propSpawns) {
      prop.localX *= exactFactor;
      prop.localY *= exactFactor;
      prop.width *= exactFactor;
      prop.height *= exactFactor;
    }
  }

  static void ApplyWorldTileScale(TilemapData& data, const float rawScale) {
    if (!std::isfinite(rawScale)) {
      return;
    }
    const float scale = std::clamp(rawScale, 0.25f, 16.0f);
    if (std::abs(scale - 1.0f) < 1e-4f) {
      return;
    }
    const int32_t baseTileSize = std::max(1, data.tileSize);
    const double scaledD = std::round(static_cast<double>(baseTileSize) * static_cast<double>(scale));
    const int32_t scaledTileSize =
        static_cast<int32_t>(std::clamp(scaledD, 1.0, static_cast<double>(std::numeric_limits<int32_t>::max())));
    const float exactFactor =
        static_cast<float>(static_cast<double>(scaledTileSize) / static_cast<double>(baseTileSize));
    data.tileSize = scaledTileSize;

    for (auto& tmpl : data.templates) {
      ScaleSingleTemplate(tmpl, scaledTileSize, exactFactor);
    }
    for (auto& pal : data.paletteTemplates) {
      ScaleSingleTemplate(pal, scaledTileSize, exactFactor);
    }
    for (auto& [_, varList] : data.templateVariants) {
      for (auto& var : varList) {
        ScaleSingleTemplate(var, scaledTileSize, exactFactor);
      }
    }
    ScaleSingleTemplate(data.borderTemplate, scaledTileSize, exactFactor);
  }
};

}  // namespace octarine::tilemap
