#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>
#include <limits>
#include <type_traits>
#include <utility>

#include "Tilemap/ChunkTemplate.h"
#include "Tilemap/TilemapMath.h"

namespace octarine::tilemap {

// Stack-local 1-entry chunk template cache for multi-tile queries (DDA raycasts, circle/AABB sweeps).
// Consecutive tile steps inside the same chunk skip repeated hash-map lookups and division/modulo
// while remaining bit-exact with GetChunkTemplate(cx, cy)->GetCollisionLocal(lx, ly).
template <typename ChunkTemplateLookupFn>
class ChunkTileQueryCache {
 public:
  ChunkTileQueryCache(
      const int32_t chunkGridWidth, const int32_t chunkGridHeight,
      ChunkTemplateLookupFn lookupChunkTemplate) noexcept(std::is_nothrow_move_constructible_v<ChunkTemplateLookupFn>)
      : lookup_chunk_template_(std::move(lookupChunkTemplate)),
        chunk_grid_width_(chunkGridWidth),
        chunk_grid_height_(chunkGridHeight) {}

  [[nodiscard]] uint8_t operator()(const int32_t globalTx, const int32_t globalTy) noexcept(
      noexcept(std::declval<ChunkTemplateLookupFn&>()(0, 0))) {
    if (chunk_grid_width_ <= 0 || chunk_grid_height_ <= 0) {
      return kTileEmpty;
    }
    if (has_cached_chunk_) {
      const auto widthU = static_cast<uint64_t>(chunk_grid_width_);
      const auto heightU = static_cast<uint64_t>(chunk_grid_height_);
      const auto lxU = static_cast<uint64_t>(static_cast<int64_t>(globalTx) - cached_base_tx_);
      const auto lyU = static_cast<uint64_t>(static_cast<int64_t>(globalTy) - cached_base_ty_);
      if (lxU < widthU && lyU < heightU) {
        return last_template_ != nullptr
                   ? last_template_->GetCollisionLocal(static_cast<int32_t>(lxU), static_cast<int32_t>(lyU))
                   : kTileEmpty;
      }
    }
    const int32_t cx = GlobalTileToChunk(globalTx, chunk_grid_width_);
    const int32_t cy = GlobalTileToChunk(globalTy, chunk_grid_height_);
    last_cx_ = cx;
    last_cy_ = cy;
    cached_base_tx_ = static_cast<int64_t>(cx) * static_cast<int64_t>(chunk_grid_width_);
    cached_base_ty_ = static_cast<int64_t>(cy) * static_cast<int64_t>(chunk_grid_height_);
    last_template_ = lookup_chunk_template_(cx, cy);
    has_cached_chunk_ = true;
    if (last_template_ == nullptr) {
      return kTileEmpty;
    }
    const int32_t lx = GlobalTileToLocalTile(globalTx, chunk_grid_width_);
    const int32_t ly = GlobalTileToLocalTile(globalTy, chunk_grid_height_);
    return last_template_->GetCollisionLocal(lx, ly);
  }

  [[nodiscard]] int32_t LastChunkX() const noexcept { return last_cx_; }
  [[nodiscard]] int32_t LastChunkY() const noexcept { return last_cy_; }
  [[nodiscard]] const ChunkTemplate* LastTemplate() const noexcept { return last_template_; }
  [[nodiscard]] bool HasCachedChunk() const noexcept { return has_cached_chunk_; }

 private:
  ChunkTemplateLookupFn lookup_chunk_template_;
  int64_t cached_base_tx_ = 0;
  int64_t cached_base_ty_ = 0;
  const ChunkTemplate* last_template_ = nullptr;
  int32_t chunk_grid_width_ = 0;
  int32_t chunk_grid_height_ = 0;
  int32_t last_cx_ = 0;
  int32_t last_cy_ = 0;
  bool has_cached_chunk_ = false;
};

struct TileRaycastHit {
  bool hit = false;
  float hitX = 0.0f;
  float hitY = 0.0f;
  float normalX = 0.0f;
  float normalY = 0.0f;
  float distance = 0.0f;
  uint8_t tileValue = kTileEmpty;
  int32_t tileX = 0;
  int32_t tileY = 0;
};

[[nodiscard]] constexpr bool MatchesCollisionMask(const uint8_t tileValue, const uint8_t mask) noexcept {
  if (tileValue == kTileEmpty || tileValue >= 8u) {
    return false;
  }
  return (mask & static_cast<uint8_t>(1u << tileValue)) != 0u;
}

namespace detail {

struct DdaState {
  int32_t tileX = 0;
  int32_t tileY = 0;
  int32_t stepX = 0;
  int32_t stepY = 0;
  float tMaxX = 0.0f;
  float tMaxY = 0.0f;
  float tDeltaX = 0.0f;
  float tDeltaY = 0.0f;
};

inline DdaState InitDda(const float x0, const float y0, const float dirX, const float dirY, const int32_t tileSize) {
  DdaState s;
  const auto ts = static_cast<double>(tileSize);
  s.tileX = WorldToGlobalTile(x0, tileSize);
  s.tileY = WorldToGlobalTile(y0, tileSize);

  constexpr float kInf = std::numeric_limits<float>::max();
  if (std::abs(dirX) > 1e-6f) {
    s.stepX = (dirX > 0.0f) ? 1 : -1;
    const double nextBoundX = (static_cast<double>(s.tileX) + (dirX > 0.0f ? 1.0 : 0.0)) * ts;
    const double tMaxX = (nextBoundX - static_cast<double>(x0)) / static_cast<double>(dirX);
    const double tDeltaX = ts / std::abs(static_cast<double>(dirX));
    s.tMaxX = std::isfinite(tMaxX)
                  ? static_cast<float>(std::clamp(tMaxX, -static_cast<double>(kInf), static_cast<double>(kInf)))
                  : kInf;
    s.tDeltaX = std::isfinite(tDeltaX) ? static_cast<float>(std::min(tDeltaX, static_cast<double>(kInf))) : kInf;
  } else {
    s.tMaxX = kInf;
    s.tDeltaX = kInf;
  }

  if (std::abs(dirY) > 1e-6f) {
    s.stepY = (dirY > 0.0f) ? 1 : -1;
    const double nextBoundY = (static_cast<double>(s.tileY) + (dirY > 0.0f ? 1.0 : 0.0)) * ts;
    const double tMaxY = (nextBoundY - static_cast<double>(y0)) / static_cast<double>(dirY);
    const double tDeltaY = ts / std::abs(static_cast<double>(dirY));
    s.tMaxY = std::isfinite(tMaxY)
                  ? static_cast<float>(std::clamp(tMaxY, -static_cast<double>(kInf), static_cast<double>(kInf)))
                  : kInf;
    s.tDeltaY = std::isfinite(tDeltaY) ? static_cast<float>(std::min(tDeltaY, static_cast<double>(kInf))) : kInf;
  } else {
    s.tMaxY = kInf;
    s.tDeltaY = kInf;
  }
  return s;
}

inline void ResolveCircleSingleTile(float& cx, float& cy, const float radius, const int32_t tx, const int32_t ty,
                                    const float ts) noexcept {
  const float minX = static_cast<float>(tx) * ts;
  const float minY = static_cast<float>(ty) * ts;
  const float maxX = minX + ts;
  const float maxY = minY + ts;
  if (!std::isfinite(minX) || !std::isfinite(minY) || !std::isfinite(maxX) || !std::isfinite(maxY)) {
    return;
  }

  const float closestX = std::clamp(cx, minX, maxX);
  const float closestY = std::clamp(cy, minY, maxY);
  const float dx = cx - closestX;
  const float dy = cy - closestY;
  const float distSq = dx * dx + dy * dy;

  if (!std::isfinite(distSq) || distSq >= radius * radius) {
    return;
  }

  if (distSq > 1e-6f) {
    const float dist = std::sqrt(distSq);
    const float push = radius - dist;
    cx += (dx / dist) * push;
    cy += (dy / dist) * push;
    return;
  }

  // Circle center is inside the solid tile AABB: push out along shortest axis to tile edge.
  const float penLeft = (cx - minX) + radius;
  const float penRight = (maxX - cx) + radius;
  const float penTop = (cy - minY) + radius;
  const float penBottom = (maxY - cy) + radius;
  const float minPen = std::min({penLeft, penRight, penTop, penBottom});
  if (minPen == penLeft) {
    cx = minX - radius;
  } else if (minPen == penRight) {
    cx = maxX + radius;
  } else if (minPen == penTop) {
    cy = minY - radius;
  } else {
    cy = maxY + radius;
  }
}

inline void ResolveAABBSingleTile(float& x, float& y, const float w, const float h, const int32_t tx, const int32_t ty,
                                  const float ts) noexcept {
  const float tileMinX = static_cast<float>(tx) * ts;
  const float tileMinY = static_cast<float>(ty) * ts;
  const float tileMaxX = tileMinX + ts;
  const float tileMaxY = tileMinY + ts;
  if (!std::isfinite(tileMinX) || !std::isfinite(tileMinY) || !std::isfinite(tileMaxX) || !std::isfinite(tileMaxY)) {
    return;
  }

  const float overlapX = std::min(x + w, tileMaxX) - std::max(x, tileMinX);
  const float overlapY = std::min(y + h, tileMaxY) - std::max(y, tileMinY);
  if (!std::isfinite(overlapX) || !std::isfinite(overlapY) || overlapX <= 0.0f || overlapY <= 0.0f) {
    return;
  }

  const float centerX = x + w * 0.5f;
  const float centerY = y + h * 0.5f;
  const float tileCenterX = tileMinX + ts * 0.5f;
  const float tileCenterY = tileMinY + ts * 0.5f;

  if (overlapX < overlapY) {
    x += (centerX < tileCenterX) ? -overlapX : overlapX;
  } else {
    y += (centerY < tileCenterY) ? -overlapY : overlapY;
  }
}

constexpr int64_t kMaxResolutionTileSpan = 256;

template <typename TileGetterFn>
inline void ResolveCirclePass(float& worldX, float& worldY, const float radius, const float ts, const int32_t minTx,
                              const int32_t maxTx, const int32_t minTy, const int32_t maxTy, const int32_t centerTx,
                              const int32_t centerTy, const bool cardinalOnly, const uint8_t collisionMask,
                              TileGetterFn& getTileByGlobal) {
  for (int64_t ty = minTy; ty <= maxTy; ++ty) {
    for (int64_t tx = minTx; tx <= maxTx; ++tx) {
      const auto itx = static_cast<int32_t>(tx);
      const auto ity = static_cast<int32_t>(ty);
      const bool isCardinal = (itx == centerTx || ity == centerTy);
      if (isCardinal != cardinalOnly) continue;
      if (MatchesCollisionMask(getTileByGlobal(itx, ity), collisionMask)) {
        ResolveCircleSingleTile(worldX, worldY, radius, itx, ity, ts);
      }
    }
  }
}

}  // namespace detail

// 2D Amanatides-Woo DDA grid raycast across positive and negative global tile coordinates.
template <typename TileGetterFn>
[[nodiscard]] TileRaycastHit RaycastTilemap(const float x0, const float y0, const float x1, const float y1,
                                            const int32_t tileSize, const uint8_t collisionMask,
                                            TileGetterFn&& getTileByGlobal) {
  auto&& getter = std::forward<TileGetterFn>(getTileByGlobal);
  TileRaycastHit result{};
  result.hitX = x1;
  result.hitY = y1;
  if (tileSize <= 0 || !std::isfinite(x0) || !std::isfinite(y0) || !std::isfinite(x1) || !std::isfinite(y1)) {
    return result;
  }

  const double dx = static_cast<double>(x1) - static_cast<double>(x0);
  const double dy = static_cast<double>(y1) - static_cast<double>(y0);
  const double maxDistD = std::hypot(dx, dy);
  if (!std::isfinite(maxDistD)) {
    return result;
  }
  const float maxDist = static_cast<float>(std::min(maxDistD, static_cast<double>(std::numeric_limits<float>::max())));
  result.distance = maxDist;

  int32_t curTx = WorldToGlobalTile(x0, tileSize);
  int32_t curTy = WorldToGlobalTile(y0, tileSize);
  const uint8_t startVal = getter(curTx, curTy);
  if (MatchesCollisionMask(startVal, collisionMask)) {
    result.hit = true;
    result.hitX = x0;
    result.hitY = y0;
    result.distance = 0.0f;
    result.tileValue = startVal;
    result.tileX = curTx;
    result.tileY = curTy;
    return result;
  }

  if (maxDistD <= 1e-5) {
    return result;
  }

  const auto dirX = static_cast<float>(dx / maxDistD);
  const auto dirY = static_cast<float>(dy / maxDistD);
  detail::DdaState dda = detail::InitDda(x0, y0, dirX, dirY, tileSize);

  constexpr int kMaxSteps = 4096;
  for (int step = 0; step < kMaxSteps; ++step) {
    float tEnter = 0.0f;
    float normX = 0.0f;
    float normY = 0.0f;
    if (dda.tMaxX < dda.tMaxY) {
      tEnter = dda.tMaxX;
      const int64_t nextX = static_cast<int64_t>(dda.tileX) + static_cast<int64_t>(dda.stepX);
      if (nextX < std::numeric_limits<int32_t>::min() || nextX > std::numeric_limits<int32_t>::max()) {
        break;
      }
      dda.tMaxX += dda.tDeltaX;
      dda.tileX = static_cast<int32_t>(nextX);
      normX = static_cast<float>(-dda.stepX);
    } else {
      tEnter = dda.tMaxY;
      const int64_t nextY = static_cast<int64_t>(dda.tileY) + static_cast<int64_t>(dda.stepY);
      if (nextY < std::numeric_limits<int32_t>::min() || nextY > std::numeric_limits<int32_t>::max()) {
        break;
      }
      dda.tMaxY += dda.tDeltaY;
      dda.tileY = static_cast<int32_t>(nextY);
      normY = static_cast<float>(-dda.stepY);
    }

    if (!std::isfinite(tEnter) || tEnter > maxDist) {
      break;
    }

    const uint8_t val = getter(dda.tileX, dda.tileY);
    if (MatchesCollisionMask(val, collisionMask)) {
      result.hit = true;
      result.distance = std::max(0.0f, tEnter);
      result.hitX = x0 + dirX * result.distance;
      result.hitY = y0 + dirY * result.distance;
      result.normalX = normX;
      result.normalY = normY;
      result.tileValue = val;
      result.tileX = dda.tileX;
      result.tileY = dda.tileY;
      return result;
    }
  }
  return result;
}

template <typename TileGetterFn>
[[nodiscard]] glm::vec2 ResolveCircleVsTilemap(float worldX, float worldY, const float radius, const int32_t tileSize,
                                               const uint8_t collisionMask, TileGetterFn&& getTileByGlobal) {
  auto&& getter = std::forward<TileGetterFn>(getTileByGlobal);
  if (tileSize <= 0 || !std::isfinite(worldX) || !std::isfinite(worldY) || !std::isfinite(radius) || radius <= 0.0f) {
    return {worldX, worldY};
  }
  const auto ts = static_cast<float>(tileSize);
  const int32_t minTx = WorldToGlobalTile(worldX - radius, tileSize);
  const int32_t maxTx = WorldToGlobalTile(worldX + radius, tileSize);
  const int32_t minTy = WorldToGlobalTile(worldY - radius, tileSize);
  const int32_t maxTy = WorldToGlobalTile(worldY + radius, tileSize);
  if (minTx > maxTx || minTy > maxTy ||
      static_cast<int64_t>(maxTx) - static_cast<int64_t>(minTx) > detail::kMaxResolutionTileSpan ||
      static_cast<int64_t>(maxTy) - static_cast<int64_t>(minTy) > detail::kMaxResolutionTileSpan) {
    return {worldX, worldY};
  }
  const int32_t centerTx = WorldToGlobalTile(worldX, tileSize);
  const int32_t centerTy = WorldToGlobalTile(worldY, tileSize);

  detail::ResolveCirclePass(worldX, worldY, radius, ts, minTx, maxTx, minTy, maxTy, centerTx, centerTy,
                            /*cardinalOnly=*/true, collisionMask, getter);
  detail::ResolveCirclePass(worldX, worldY, radius, ts, minTx, maxTx, minTy, maxTy, centerTx, centerTy,
                            /*cardinalOnly=*/false, collisionMask, getter);
  return {worldX, worldY};
}

template <typename TileGetterFn>
[[nodiscard]] glm::vec2 ResolveAABBVsTilemap(float worldX, float worldY, const float width, const float height,
                                             const int32_t tileSize, const uint8_t collisionMask,
                                             TileGetterFn&& getTileByGlobal) {
  auto&& getter = std::forward<TileGetterFn>(getTileByGlobal);
  if (tileSize <= 0 || !std::isfinite(worldX) || !std::isfinite(worldY) || !std::isfinite(width) ||
      !std::isfinite(height) || width <= 0.0f || height <= 0.0f) {
    return {worldX, worldY};
  }
  const auto ts = static_cast<float>(tileSize);
  const int32_t minTx = WorldToGlobalTile(worldX, tileSize);
  const int32_t maxTx = WorldToGlobalTile(worldX + width - 1e-4f, tileSize);
  const int32_t minTy = WorldToGlobalTile(worldY, tileSize);
  const int32_t maxTy = WorldToGlobalTile(worldY + height - 1e-4f, tileSize);
  if (minTx > maxTx || minTy > maxTy ||
      static_cast<int64_t>(maxTx) - static_cast<int64_t>(minTx) > detail::kMaxResolutionTileSpan ||
      static_cast<int64_t>(maxTy) - static_cast<int64_t>(minTy) > detail::kMaxResolutionTileSpan) {
    return {worldX, worldY};
  }

  for (int64_t ty = minTy; ty <= maxTy; ++ty) {
    for (int64_t tx = minTx; tx <= maxTx; ++tx) {
      const auto itx = static_cast<int32_t>(tx);
      const auto ity = static_cast<int32_t>(ty);
      if (MatchesCollisionMask(getter(itx, ity), collisionMask)) {
        detail::ResolveAABBSingleTile(worldX, worldY, width, height, itx, ity, ts);
      }
    }
  }
  return {worldX, worldY};
}

}  // namespace octarine::tilemap
