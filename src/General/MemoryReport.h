#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

#include "ECS/Registry.h"
#include "General/SystemMemory.h"

struct lua_State;

namespace octarine {

struct MemoryReportEntry {
  std::string name{};
  std::string category{};
  std::uint64_t bytes = 0U;
  std::string detail{};
};

struct EngineStoreMemory {
  std::uint64_t texturesBytes = 0U;
  std::size_t textureCount = 0U;
  std::uint64_t audioBytes = 0U;
  std::size_t audioCount = 0U;
  std::uint64_t fontsBytes = 0U;
  std::uint64_t glyphAtlasesBytes = 0U;  // Sub-breakdown included inside fontsBytes
  std::size_t fontCount = 0U;
  std::uint64_t particleWorldBytes = 0U;
  std::uint64_t renderQueueBytes = 0U;
  std::uint64_t tilemapParsedCacheBytes = 0U;
  std::uint64_t tilemapActiveAndVariantMeshBytes = 0U;
};

using MemoryReportProviderFn = std::function<void(std::vector<MemoryReportEntry>& outEntries)>;

struct MemoryReportSnapshot {
  SystemMemory::ProcessMemorySnapshot process{};
  RegistryMemoryStats ecs{};
  bool hasEcsStats = false;
  EngineStoreMemory engineStores{};
  double luaGcKb = 0.0;
  std::uint64_t luaGcBytes = 0U;
  std::vector<MemoryReportEntry> customEntries{};
  std::uint64_t accountedBytes = 0U;
  std::uint64_t unaccountedRssBytes = 0U;

  [[nodiscard]] nlohmann::json ToJson() const;
  [[nodiscard]] std::string FormatText() const;
};

class MemoryReport {
 public:
  // Strictly pull-based memory snapshot (zero per-frame work). Aggregates OS process memory,
  // ECS chunk arenas, engine store totals, Lua GC heap bytes, registered custom game-module
  // providers, and optional caller-provided custom entries.
  [[nodiscard]] static MemoryReportSnapshot Capture(const Registry* registry, lua_State* lua = nullptr,
                                                    const EngineStoreMemory& engineStores = {},
                                                    const std::vector<MemoryReportEntry>& extraEntries = {});

  // Registers or replaces a pull-based provider callback invoked during Capture().
  // Game modules can register their native grid/cache memory reporters once at init.
  static void RegisterProvider(std::string name, MemoryReportProviderFn provider);
  static bool UnregisterProvider(std::string_view name);
  static void ClearProviders();
};

// Duck-typed header-only helper allowing higher-layer callers (octarine_engine, game modules)
// to populate EngineStoreMemory from a Registry without adding upward includes to octarine_core.
template <typename TAssetManager, typename TParticleWorld, typename TRenderQueue, typename TTilemapSystem>
[[nodiscard]] EngineStoreMemory CollectEngineStoreMemory(const Registry& registry) {
  EngineStoreMemory out{};
  if (const auto* assets = registry.TryGet<TAssetManager>()) {
    out.texturesBytes = assets->GetTextureStore().GetEstimatedMemoryBytes();
    out.textureCount = assets->GetTextureStore().All().size();
    out.audioBytes = assets->GetAudioClipStore().GetEstimatedMemoryBytes();
    out.audioCount = assets->GetAudioClipStore().All().size();
    out.fontsBytes = assets->GetFontStore().GetEstimatedMemoryBytes();
    out.glyphAtlasesBytes = assets->GetFontStore().GetGlyphAtlasMemoryBytes();
    out.fontCount = assets->GetFontStore().All().size();
  }
  if (const auto* particles = registry.TryGet<TParticleWorld>()) {
    out.particleWorldBytes = particles->GetEstimatedMemoryBytes();
  }
  if (const auto* renderQueue = registry.TryGet<TRenderQueue>()) {
    out.renderQueueBytes = renderQueue->GetEstimatedMemoryBytes();
  }
  if (const auto* tilemap = registry.TryGet<TTilemapSystem>()) {
    const auto tm = tilemap->GetEstimatedMemoryBytes();
    out.tilemapParsedCacheBytes = tm.parsedCacheBytes;
    out.tilemapActiveAndVariantMeshBytes = tm.activeAndVariantMeshBytes;
  }
  return out;
}

}  // namespace octarine
