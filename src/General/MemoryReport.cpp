#include "General/MemoryReport.h"

#include <algorithm>
#include <iomanip>
#include <lua.hpp>
#include <mutex>
#include <sstream>
#include <utility>

namespace octarine {

namespace {

constexpr double kBytesPerMiB = 1024.0 * 1024.0;
constexpr double kBytesPerKiB = 1024.0;

struct NamedProvider {
  std::string name{};
  MemoryReportProviderFn fn{};
};

struct ProviderRegistry {
  std::mutex mutex{};
  std::vector<NamedProvider> providers{};
};

ProviderRegistry& GetProviderRegistry() {
  static ProviderRegistry registry{};
  return registry;
}

[[nodiscard]] double BytesToMiB(const std::uint64_t bytes) noexcept {
  return static_cast<double>(bytes) / kBytesPerMiB;
}

void AppendProcessText(std::ostringstream& os, const SystemMemory::ProcessMemorySnapshot& p) {
  os << "  Process OS:\n";
  os << "    resident_rss      : " << BytesToMiB(p.residentBytes) << " MiB (" << p.residentBytes << " B)\n";
  os << "    peak_rss_hwm      : " << BytesToMiB(p.peakRssBytes) << " MiB (" << p.peakRssBytes << " B)\n";
  if (p.physFootprintBytes > 0U) {
    os << "    phys_footprint    : " << BytesToMiB(p.physFootprintBytes) << " MiB (" << p.physFootprintBytes << " B)\n";
  }
  if (p.pssBytes > 0U || p.rssAnonBytes > 0U || p.rssFileBytes > 0U || p.rssShmemBytes > 0U) {
    os << "    linux_smaps       : pss=" << BytesToMiB(p.pssBytes) << " MiB anon=" << BytesToMiB(p.rssAnonBytes)
       << " MiB file=" << BytesToMiB(p.rssFileBytes) << " MiB shmem=" << BytesToMiB(p.rssShmemBytes) << " MiB\n";
  }
}

void AppendEngineStoresText(std::ostringstream& os, const EngineStoreMemory& s) {
  os << "  Engine Stores:\n";
  os << "    textures          : " << BytesToMiB(s.texturesBytes) << " MiB (" << s.textureCount << " handles)\n";
  os << "    audio_clips       : " << BytesToMiB(s.audioBytes) << " MiB (" << s.audioCount << " handles)\n";
  os << "    fonts_total       : " << BytesToMiB(s.fontsBytes) << " MiB (" << s.fontCount
     << " handles, glyph_atlases=" << BytesToMiB(s.glyphAtlasesBytes) << " MiB)\n";
  os << "    particle_world    : " << BytesToMiB(s.particleWorldBytes) << " MiB\n";
  os << "    render_queue      : " << BytesToMiB(s.renderQueueBytes) << " MiB\n";
  os << "    tilemap_active    : " << BytesToMiB(s.tilemapActiveAndVariantMeshBytes) << " MiB\n";
  os << "    tilemap_cache     : " << BytesToMiB(s.tilemapParsedCacheBytes) << " MiB\n";
}

}  // namespace

void MemoryReport::RegisterProvider(std::string name, MemoryReportProviderFn provider) {
  if (name.empty() || !provider) {
    return;
  }
  auto& reg = GetProviderRegistry();
  const std::scoped_lock lock(reg.mutex);
  for (auto& existing : reg.providers) {
    if (existing.name == name) {
      existing.fn = std::move(provider);
      return;
    }
  }
  reg.providers.push_back(NamedProvider{std::move(name), std::move(provider)});
}

bool MemoryReport::UnregisterProvider(const std::string_view name) {
  auto& reg = GetProviderRegistry();
  const std::scoped_lock lock(reg.mutex);
  const auto removed = std::erase_if(reg.providers, [&](const NamedProvider& p) { return p.name == name; });
  return removed > 0U;
}

void MemoryReport::ClearProviders() {
  auto& reg = GetProviderRegistry();
  const std::scoped_lock lock(reg.mutex);
  reg.providers.clear();
}

MemoryReportSnapshot MemoryReport::Capture(const Registry* registry, lua_State* lua,
                                           const EngineStoreMemory& engineStores,
                                           const std::vector<MemoryReportEntry>& extraEntries) {
  MemoryReportSnapshot snap{};
  snap.process = SystemMemory::GetProcessMemorySnapshot();
  snap.engineStores = engineStores;

  if (registry != nullptr) {
    snap.ecs = registry->ComputeMemoryStats();
    snap.hasEcsStats = true;
  }

  if (lua != nullptr) {
    const int kb = lua_gc(lua, LUA_GCCOUNT, 0);
    const int remBytes = lua_gc(lua, LUA_GCCOUNTB, 0);
    if (kb >= 0 && remBytes >= 0) {
      snap.luaGcBytes = (static_cast<std::uint64_t>(kb) * 1024ULL) + static_cast<std::uint64_t>(remBytes);
      snap.luaGcKb = static_cast<double>(snap.luaGcBytes) / kBytesPerKiB;
    }
  }

  // Copy provider callbacks under the lock, then invoke outside the lock to prevent re-entrancy deadlocks.
  std::vector<MemoryReportProviderFn> providersSnapshot;
  {
    auto& reg = GetProviderRegistry();
    const std::scoped_lock lock(reg.mutex);
    providersSnapshot.reserve(reg.providers.size());
    for (const auto& entry : reg.providers) {
      providersSnapshot.push_back(entry.fn);
    }
  }
  for (const auto& provider : providersSnapshot) {
    if (provider) {
      provider(snap.customEntries);
    }
  }
  for (const auto& extra : extraEntries) {
    snap.customEntries.push_back(extra);
  }

  std::uint64_t accounted = 0U;
  if (snap.hasEcsStats) {
    accounted += static_cast<std::uint64_t>(snap.ecs.chunkArenaBytes);
  }
  accounted += snap.engineStores.texturesBytes;
  accounted += snap.engineStores.audioBytes;
  accounted += snap.engineStores.fontsBytes;
  accounted += snap.engineStores.particleWorldBytes;
  accounted += snap.engineStores.renderQueueBytes;
  accounted += snap.engineStores.tilemapParsedCacheBytes;
  accounted += snap.engineStores.tilemapActiveAndVariantMeshBytes;
  accounted += snap.luaGcBytes;
  for (const auto& entry : snap.customEntries) {
    accounted += entry.bytes;
  }

  snap.accountedBytes = accounted;
  snap.unaccountedRssBytes = (snap.process.residentBytes > accounted) ? (snap.process.residentBytes - accounted) : 0U;
  return snap;
}

nlohmann::json MemoryReportSnapshot::ToJson() const {
  nlohmann::json customArr = nlohmann::json::array();
  for (const auto& entry : customEntries) {
    customArr.push_back({
        {"name", entry.name},
        {"category", entry.category},
        {"bytes", entry.bytes},
        {"mb", BytesToMiB(entry.bytes)},
        {"detail", entry.detail},
    });
  }

  return nlohmann::json{
      {"process",
       {
           {"resident_bytes", process.residentBytes},
           {"phys_footprint_bytes", process.physFootprintBytes},
           {"peak_rss_bytes", process.peakRssBytes},
           {"pss_bytes", process.pssBytes},
           {"rss_anon_bytes", process.rssAnonBytes},
           {"rss_file_bytes", process.rssFileBytes},
           {"rss_shmem_bytes", process.rssShmemBytes},
       }},
      {"ecs",
       {
           {"available", hasEcsStats},
           {"archetype_count", ecs.archetypeCount},
           {"non_empty_archetypes", ecs.nonEmptyArchetypes},
           {"total_chunks", ecs.totalChunks},
           {"chunk_arena_bytes", ecs.chunkArenaBytes},
           {"payload_used_bytes", ecs.payloadUsedBytes},
           {"occupied_slots", ecs.occupiedSlots},
           {"active_slots", ecs.activeSlots},
           {"total_slot_capacity", ecs.totalSlotCapacity},
           {"chunk_fill_pct", ecs.chunkFillPct},
           {"active_fill_pct", ecs.activeFillPct},
           {"byte_utilization_pct", ecs.byteUtilizationPct},
       }},
      {"engine_stores",
       {
           {"textures_bytes", engineStores.texturesBytes},
           {"texture_count", engineStores.textureCount},
           {"audio_bytes", engineStores.audioBytes},
           {"audio_count", engineStores.audioCount},
           {"fonts_bytes", engineStores.fontsBytes},
           {"glyph_atlases_bytes", engineStores.glyphAtlasesBytes},
           {"font_count", engineStores.fontCount},
           {"particle_world_bytes", engineStores.particleWorldBytes},
           {"render_queue_bytes", engineStores.renderQueueBytes},
           {"tilemap_parsed_cache_bytes", engineStores.tilemapParsedCacheBytes},
           {"tilemap_active_and_variant_mesh_bytes", engineStores.tilemapActiveAndVariantMeshBytes},
       }},
      {"lua",
       {
           {"gc_bytes", luaGcBytes},
           {"gc_kb", luaGcKb},
       }},
      {"custom_entries", std::move(customArr)},
      {"summary",
       {
           {"accounted_bytes", accountedBytes},
           {"unaccounted_rss_bytes", unaccountedRssBytes},
           {"accounted_mb", BytesToMiB(accountedBytes)},
           {"unaccounted_rss_mb", BytesToMiB(unaccountedRssBytes)},
           {"resident_mb", BytesToMiB(process.residentBytes)},
           {"peak_rss_mb", BytesToMiB(process.peakRssBytes)},
           {"phys_footprint_mb", BytesToMiB(process.physFootprintBytes)},
       }},
  };
}

std::string MemoryReportSnapshot::FormatText() const {
  std::ostringstream os;
  os << std::fixed << std::setprecision(2);
  os << "=== Octarine Memory Report ===\n";
  AppendProcessText(os, process);

  if (hasEcsStats) {
    os << "  ECS Registry:\n";
    os << "    chunk_arenas      : " << BytesToMiB(static_cast<std::uint64_t>(ecs.chunkArenaBytes)) << " MiB ("
       << ecs.totalChunks << " chunks, " << ecs.archetypeCount << " archetypes, fill=" << ecs.chunkFillPct
       << "%, payload=" << BytesToMiB(static_cast<std::uint64_t>(ecs.payloadUsedBytes)) << " MiB)\n";
  }

  AppendEngineStoresText(os, engineStores);
  os << "  Lua VM:\n";
  os << "    lua_gc_heap       : " << BytesToMiB(luaGcBytes) << " MiB (" << luaGcKb << " KiB)\n";

  if (!customEntries.empty()) {
    os << "  Custom / Game Entries:\n";
    for (const auto& entry : customEntries) {
      os << "    " << entry.name;
      if (!entry.category.empty()) {
        os << " [" << entry.category << "]";
      }
      os << " : " << BytesToMiB(entry.bytes) << " MiB (" << entry.bytes << " B)";
      if (!entry.detail.empty()) {
        os << " - " << entry.detail;
      }
      os << "\n";
    }
  }

  os << "  Summary:\n";
  os << "    accounted_total   : " << BytesToMiB(accountedBytes) << " MiB\n";
  os << "    unaccounted_rss   : " << BytesToMiB(unaccountedRssBytes) << " MiB\n";
  return os.str();
}

}  // namespace octarine
