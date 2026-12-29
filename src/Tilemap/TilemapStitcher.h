#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "Tilemap/ChunkTemplate.h"
#include "Tilemap/TilemapMath.h"

namespace octarine::tilemap {

class TilemapStitcher {
 public:
  [[nodiscard]] static const ChunkTemplate* SelectTemplate(const TilemapData& project, const StitchMode mode,
                                                           const uint32_t seed, const int32_t chunkX,
                                                           const int32_t chunkY) noexcept {
    if (project.templates.empty()) {
      return &project.borderTemplate;
    }

    switch (mode) {
      case StitchMode::Toroidal:
        return SelectToroidal(project, chunkX, chunkY);
      case StitchMode::ProceduralHash:
        return SelectProceduralHash(project, seed, chunkX, chunkY);
      case StitchMode::ArenaFixed:
        return SelectArenaFixed(project, chunkX, chunkY);
    }
    return &project.templates.front();
  }

 private:
  [[nodiscard]] static const ChunkTemplate* FindByGridCoord(const TilemapData& project, const int32_t gx,
                                                            const int32_t gy) noexcept {
    for (const auto& tmpl : project.templates) {
      if (tmpl.gridX == gx && tmpl.gridY == gy) {
        return &tmpl;
      }
    }
    return nullptr;
  }

  [[nodiscard]] static const ChunkTemplate* SelectToroidal(const TilemapData& project, const int32_t chunkX,
                                                           const int32_t chunkY) noexcept {
    const int32_t cols = std::max(1, project.gridCols);
    const int32_t rows = std::max(1, project.gridRows);
    const int32_t wrappedX = PositiveMod(chunkX, cols);
    const int32_t wrappedY = PositiveMod(chunkY, rows);
    if (const auto* match = FindByGridCoord(project, wrappedX, wrappedY)) {
      return match;
    }
    const uint64_t linearIdx =
        static_cast<uint64_t>(wrappedY) * static_cast<uint64_t>(cols) + static_cast<uint64_t>(wrappedX);
    const size_t fallbackIdx = static_cast<size_t>(linearIdx % project.templates.size());
    return &project.templates[fallbackIdx];
  }

  [[nodiscard]] static bool ShouldFilterConstrainedSockets(const TilemapData& project) noexcept {
    bool hasUnconstrained = false;
    bool hasAnyEdgeSockets = false;
    for (const auto& tmpl : project.templates) {
      if (tmpl.HasEdgeSockets()) {
        hasAnyEdgeSockets = true;
      }
      if (tmpl.IsUnconstrainedSocketTemplate()) {
        hasUnconstrained = true;
      }
    }
    return hasAnyEdgeSockets && hasUnconstrained;
  }

  [[nodiscard]] static const ChunkTemplate* SelectProceduralHash(const TilemapData& project, const uint32_t seed,
                                                                 const int32_t chunkX, const int32_t chunkY) noexcept {
    const bool filterConstrained = ShouldFilterConstrainedSockets(project);

    double totalWeight = 0.0;
    size_t candidateCount = 0;
    for (const auto& tmpl : project.templates) {
      if (filterConstrained && !tmpl.IsUnconstrainedSocketTemplate()) {
        continue;
      }
      if (std::isfinite(tmpl.weight) && tmpl.weight > 0.0f) {
        totalWeight += static_cast<double>(tmpl.weight);
      }
      ++candidateCount;
    }
    const uint64_t h = HashChunkCoord(chunkX, chunkY, seed);
    if (!std::isfinite(totalWeight) || totalWeight <= 0.0001 || candidateCount == 0) {
      return &project.templates[static_cast<size_t>(h % project.templates.size())];
    }

    // Use 24 bits of precision for uniform [0, totalWeight) selection.
    constexpr double kInv24Bit = 1.0 / static_cast<double>(1u << 24u);
    const double roll = (static_cast<double>(h & 0xFFFFFFULL) * kInv24Bit) * totalWeight;
    double accum = 0.0;
    const ChunkTemplate* lastCandidate = &project.templates.back();
    for (const auto& tmpl : project.templates) {
      if (filterConstrained && !tmpl.IsUnconstrainedSocketTemplate()) {
        continue;
      }
      lastCandidate = &tmpl;
      if (std::isfinite(tmpl.weight) && tmpl.weight > 0.0f) {
        accum += static_cast<double>(tmpl.weight);
      }
      if (roll <= accum) {
        return &tmpl;
      }
    }
    return lastCandidate;
  }

  [[nodiscard]] static const ChunkTemplate* SelectArenaFixed(const TilemapData& project, const int32_t chunkX,
                                                             const int32_t chunkY) noexcept {
    const int32_t cols = std::max(1, project.gridCols);
    const int32_t rows = std::max(1, project.gridRows);
    if (chunkX < 0 || chunkX >= cols || chunkY < 0 || chunkY >= rows) {
      return &project.borderTemplate;
    }
    if (const auto* match = FindByGridCoord(project, chunkX, chunkY)) {
      return match;
    }
    return &project.borderTemplate;
  }
};

}  // namespace octarine::tilemap
