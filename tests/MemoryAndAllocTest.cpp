// Unit tests for FrameAllocTracker, SystemMemory snapshot, pull-based engine store
// memory estimates, and MemoryReport ledger.
// Compiled as a standalone executable with OCTARINE_ALLOC_TRACKING=1 and
// FrameAllocTracker.cpp linked directly so global operator new/delete overrides stay
// isolated from other test suites.

#include <SDL3/SDL.h>
#include <SDL3_mixer/SDL_mixer.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <glm/glm.hpp>
#include <iostream>
#include <lua.hpp>
#include <new>
#include <nlohmann/json.hpp>
#include <optional>
#include <sol/sol.hpp>
#include <string>
#include <thread>
#include <vector>

#include "AssetManager/AssetManager.h"
#include "AssetManager/AudioClipStore.h"
#include "AssetManager/FontStore.h"
#include "AssetManager/GlyphAtlas.h"
#include "AssetManager/TextureStore.h"
#include "Components/PositionComponent.h"
#include "Components/ScriptComponent.h"
#include "ECS/Registry.h"
#include "Engine/SceneLoader.h"
#include "Game/EngineContext.h"
#include "General/EnvVar.h"
#include "General/FrameAllocTracker.h"
#include "General/Logger.h"
#include "General/MemoryReport.h"
#include "General/PerformanceTracker.h"
#include "General/SystemMemory.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/LuaTableSaveCodec.h"
#include "Lua/Modules/GameModuleLuaBinding.h"
#include "Renderer/RenderQueue.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/TilemapSystem.h"
#include "TestBuildConfig.h"
#include "TestHarness.h"
#include "Tilemap/ChunkTemplate.h"
#include "stb/stb_image_write.h"

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define OCTARINE_TEST_HAS_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#define OCTARINE_TEST_HAS_SANITIZER 1
#endif
#endif

using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

class ScopedEnvVar {
 public:
  ScopedEnvVar(std::string name, const std::optional<std::string>& value)
      : name_(std::move(name)), previous_(octarine::GetEnvOpt(name_.c_str())) {
    Apply(value);
  }
  ~ScopedEnvVar() { Apply(previous_); }
  ScopedEnvVar(const ScopedEnvVar&) = delete;
  ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
  ScopedEnvVar(ScopedEnvVar&&) = delete;
  ScopedEnvVar& operator=(ScopedEnvVar&&) = delete;

 private:
  void Apply(const std::optional<std::string>& value) const {
#ifdef _MSC_VER
    _putenv_s(name_.c_str(), value.has_value() ? value->c_str() : "");
#else
    if (value.has_value()) {
      setenv(name_.c_str(), value->c_str(), 1);
    } else {
      unsetenv(name_.c_str());
    }
#endif
  }
  std::string name_;
  std::optional<std::string> previous_;
};

bool WriteSolidPng(const std::string& path, const int w, const int h) {
  std::vector<unsigned char> pixels(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4U, 200U);
  return stbi_write_png(path.c_str(), w, h, 4, pixels.data(), w * 4) != 0;
}

std::vector<std::uint8_t> BuildSyntheticPcm16Wav(const std::uint32_t sampleRate, const std::uint32_t numFrames) {
  constexpr std::uint16_t kChannels = 1U;
  constexpr std::uint16_t kBitsPerSample = 16U;
  const std::uint32_t dataBytes = numFrames * kChannels * (kBitsPerSample / 8U);
  const std::uint32_t riffSize = 36U + dataBytes;
  const std::uint32_t byteRate = sampleRate * kChannels * (kBitsPerSample / 8U);
  const auto blockAlign = static_cast<std::uint16_t>(kChannels * (kBitsPerSample / 8U));

  std::vector<std::uint8_t> wav;
  wav.reserve(44U + dataBytes);
  auto pushStr = [&](const char* s) {
    for (int i = 0; i < 4; ++i) {
      wav.push_back(static_cast<std::uint8_t>(s[i]));
    }
  };
  auto pushU16 = [&](const std::uint16_t v) {
    const unsigned int uv = v;
    wav.push_back(static_cast<std::uint8_t>(uv & 0xFFU));
    wav.push_back(static_cast<std::uint8_t>((uv >> 8U) & 0xFFU));
  };
  auto pushU32 = [&](const std::uint32_t v) {
    wav.push_back(static_cast<std::uint8_t>(v & 0xFFU));
    wav.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
    wav.push_back(static_cast<std::uint8_t>((v >> 16U) & 0xFFU));
    wav.push_back(static_cast<std::uint8_t>((v >> 24U) & 0xFFU));
  };

  pushStr("RIFF");
  pushU32(riffSize);
  pushStr("WAVE");
  pushStr("fmt ");
  pushU32(16U);
  pushU16(1U);  // PCM
  pushU16(kChannels);
  pushU32(sampleRate);
  pushU32(byteRate);
  pushU16(blockAlign);
  pushU16(kBitsPerSample);
  pushStr("data");
  pushU32(dataBytes);
  wav.resize(44U + dataBytes, 0U);
  return wav;
}

octarine::tilemap::TilemapData BuildSyntheticTilemapData() {
  octarine::tilemap::TilemapData data{};
  data.sourceFormat = "custom";
  data.tileSize = 16;
  data.chunkGridWidth = 8;
  data.chunkGridHeight = 8;
  data.gridCols = 1;
  data.gridRows = 1;

  octarine::tilemap::ChunkTemplate tmpl{};
  tmpl.identifier = "chunk_0";
  tmpl.tileSize = 16;
  tmpl.gridWidth = 8;
  tmpl.gridHeight = 8;

  octarine::tilemap::TileLayerMesh layer{};
  layer.layerName = "Ground";
  layer.MutableVertices().resize(64U);
  layer.MutableIndices().resize(96U);
  tmpl.staticLayers.push_back(std::move(layer));
  data.templates.push_back(std::move(tmpl));
  return data;
}

void TestSystemMemorySnapshot() {
  std::cout << "[SystemMemory] OS process memory snapshot & Linux /proc parser\n";
  const auto snap = SystemMemory::GetProcessMemorySnapshot();
  Check(snap.residentBytes > 0U, "GetProcessMemorySnapshot reports residentBytes > 0");
  Check(snap.peakRssBytes > 0U, "GetProcessMemorySnapshot reports peakRssBytes (HWM) > 0");
#if defined(__APPLE__)
  Check(snap.physFootprintBytes > 0U, "macOS TASK_VM_INFO reports physFootprintBytes > 0");
#endif

  // Deterministic cross-platform validation of Linux smaps_rollup + status KiB parsing.
  constexpr std::string_view kSampleSmapsRollup =
      "55a4c1e00000-7ffd92f00000 ---p 00000000 00:00 0 [rollup]\n"
      "Rss:              102400 kB\n"
      "Pss:               96000 kB\n"
      "RssAnon:           80000 kB\n"
      "RssFile:           20000 kB\n"
      "RssShmem:           2400 kB\n";
  constexpr std::string_view kSampleStatus =
      "Name:\tOctarineEngine\n"
      "VmHWM:\t  150000 kB\n"
      "VmRSS:\t  102400 kB\n";

  SystemMemory::ProcessMemorySnapshot parsed{};
  SystemMemory::ParseLinuxProcMemoryText(kSampleSmapsRollup, kSampleStatus, parsed);
  CheckEq(parsed.residentBytes, 102400ULL * 1024ULL, "Linux smaps_rollup Rss parsed in bytes");
  CheckEq(parsed.pssBytes, 96000ULL * 1024ULL, "Linux smaps_rollup Pss parsed in bytes");
  CheckEq(parsed.rssAnonBytes, 80000ULL * 1024ULL, "Linux smaps_rollup RssAnon parsed in bytes");
  CheckEq(parsed.rssFileBytes, 20000ULL * 1024ULL, "Linux smaps_rollup RssFile parsed in bytes");
  CheckEq(parsed.rssShmemBytes, 2400ULL * 1024ULL, "Linux smaps_rollup RssShmem parsed in bytes");
  CheckEq(parsed.peakRssBytes, 150000ULL * 1024ULL, "Linux status VmHWM parsed in bytes");

  // Also test fallback where RssAnon/RssFile/RssShmem live in /proc/self/status only.
  constexpr std::string_view kStatusOnlyRssSplit =
      "VmHWM:\t  64000 kB\n"
      "VmRSS:\t  32000 kB\n"
      "RssAnon:\t  24000 kB\n"
      "RssFile:\t   7000 kB\n"
      "RssShmem:\t   1000 kB\n";
  SystemMemory::ProcessMemorySnapshot parsedStatusOnly{};
  SystemMemory::ParseLinuxProcMemoryText("", kStatusOnlyRssSplit, parsedStatusOnly);
  CheckEq(parsedStatusOnly.residentBytes, 32000ULL * 1024ULL, "Linux status VmRSS fallback parsed");
  CheckEq(parsedStatusOnly.rssAnonBytes, 24000ULL * 1024ULL, "Linux status RssAnon fallback parsed");
  CheckEq(parsedStatusOnly.rssFileBytes, 7000ULL * 1024ULL, "Linux status RssFile fallback parsed");
  CheckEq(parsedStatusOnly.rssShmemBytes, 1000ULL * 1024ULL, "Linux status RssShmem fallback parsed");
}

void TestStoreEstimatesAndMemoryReport() {
  std::cout << "[MemoryReport] Store estimates, Registry, Lua GC, providers, and JSON\n";
  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "octarine_mem_alloc_test";
  std::error_code ec;
  std::filesystem::remove_all(tmpDir, ec);
  std::filesystem::create_directories(tmpDir, ec);

  // 1. TextureStore estimate via headless software renderer.
  SDL_Surface* surface = SDL_CreateSurface(64, 64, SDL_PIXELFORMAT_RGBA32);
  SDL_Renderer* renderer = surface != nullptr ? SDL_CreateSoftwareRenderer(surface) : nullptr;
  Check(renderer != nullptr, "software renderer created for TextureStore memory test");

  TextureStore texStore;
  CheckEq(texStore.GetEstimatedMemoryBytes(), std::size_t{0U}, "empty TextureStore estimates 0 bytes");
  if (renderer != nullptr) {
    const std::string pngPath = (tmpDir / "tex_16x8.png").string();
    Check(WriteSolidPng(pngPath, 16, 8), "16x8 test PNG written");
    SDL_Texture* tex = texStore.Add(renderer, "tex16x8", SDL_IOFromFile(pngPath.c_str(), "rb"), pngPath);
    Check(tex != nullptr, "TextureStore loaded 16x8 texture");
    CheckEq(texStore.GetEstimatedMemoryBytes(), std::size_t{16U} * std::size_t{8U} * std::size_t{4U},
            "TextureStore estimates 16 * 8 * 4 = 512 bytes");
    texStore.Remove("tex16x8");
    CheckEq(texStore.GetEstimatedMemoryBytes(), std::size_t{0U}, "TextureStore returns to 0 after Remove");
  }

  // 2. AudioClipStore estimate via offline MIX_CreateMixer.
  AudioClipStore audioStore;
  CheckEq(audioStore.GetEstimatedMemoryBytes(), std::size_t{0U}, "empty AudioClipStore estimates 0 bytes");
  if (MIX_Init()) {
    SDL_AudioSpec spec{SDL_AUDIO_F32, 1, 48000};
    if (MIX_Mixer* mixer = MIX_CreateMixer(&spec); mixer != nullptr) {
      const auto wav = BuildSyntheticPcm16Wav(48000U, 512U);
      SDL_IOStream* io1 = SDL_IOFromConstMem(wav.data(), wav.size());
      MIX_Audio* sfx = audioStore.Add(mixer, "sfx1", io1, /*stream=*/false, "mem://sfx1.wav");
      Check(sfx != nullptr, "AudioClipStore loaded synthetic predecoded WAV");
      const std::size_t sfxBytes = audioStore.GetEstimatedMemoryBytes();
      Check(sfxBytes >= 1024U, "AudioClipStore predecoded clip estimates >= 1024 bytes");

      SDL_IOStream* io2 = SDL_IOFromConstMem(wav.data(), wav.size());
      MIX_Audio* bgm = audioStore.Add(mixer, "bgm1", io2, /*stream=*/true, "mem://bgm1.wav");
      Check(bgm != nullptr, "AudioClipStore loaded synthetic streamed WAV");
      Check(audioStore.GetEstimatedMemoryBytes() > sfxBytes, "AudioClipStore grows when second clip added");

      audioStore.Remove("sfx1");
      audioStore.Remove("bgm1");
      CheckEq(audioStore.GetEstimatedMemoryBytes(), std::size_t{0U}, "AudioClipStore returns to 0 after Remove");
      MIX_DestroyMixer(mixer);
    }
    MIX_Quit();
  }

  // 3. FontStore + GlyphAtlas estimate.
  FontStore fontStore;
  CheckEq(fontStore.GetEstimatedMemoryBytes(), std::size_t{0U}, "empty FontStore estimates 0 bytes");
  CheckEq(fontStore.GetGlyphAtlasMemoryBytes(), std::size_t{0U}, "empty FontStore glyph atlas estimates 0 bytes");
  const GlyphAtlas emptyAtlas;
  CheckEq(emptyAtlas.GetEstimatedMemoryBytes(), std::size_t{0U}, "empty GlyphAtlas estimates 0 bytes");

  if (TTF_Init()) {
    const std::filesystem::path fixtureFont = std::filesystem::path(ASSET_TEST_FIXTURE_DIR) / "fonts/main.ttf";
    if (std::filesystem::exists(fixtureFont)) {
      if (SDL_IOStream* fontIo = SDL_IOFromFile(fixtureFont.string().c_str(), "rb"); fontIo != nullptr) {
        if (TTF_Font* f = fontStore.Add("main-16", fontIo, 16.0F, ""); f != nullptr) {
          Check(fontStore.GetEstimatedMemoryBytes() > 0U, "FontStore estimates > 0 bytes after loading TTF");
          fontStore.Remove("main-16");
          CheckEq(fontStore.GetEstimatedMemoryBytes(), std::size_t{0U}, "FontStore returns to 0 after Remove");
        }
      }
      if (SDL_IOStream* fontIo2 = SDL_IOFromFile(fixtureFont.string().c_str(), "rb"); fontIo2 != nullptr) {
        if (TTF_Font* f2 = fontStore.Add("main-clear-16", fontIo2, 16.0F, ""); f2 != nullptr) {
          fontStore.Clear();
          CheckEq(fontStore.GetGlyphAtlasMemoryBytes(), std::size_t{0U},
                  "FontStore::Clear resets glyph atlas memory bytes to 0");
          CheckEq(fontStore.GetEstimatedMemoryBytes(), std::size_t{0U},
                  "FontStore::Clear resets total memory estimate to 0");
        }
      }
    }
    TTF_Quit();
  }

  // 4. ParticleWorld, RenderQueue, and TilemapSystem estimates + MemoryReport aggregation.
  Registry registry;
  for (int i = 0; i < 64; ++i) {
    const Entity e = registry.CreateEntity();
    registry.AddComponent(e, PositionComponent{glm::vec2{static_cast<float>(i), static_cast<float>(i)}});
  }

  auto& pWorld = registry.Set<octarine::particles::ParticleWorld>(octarine::particles::ParticleWorld(16U, 8U));
  const std::size_t pWorldBytes = pWorld.GetEstimatedMemoryBytes();
  const std::size_t minParticleBytes =
      (16U * sizeof(octarine::particles::ParticleBlock2D)) + (8U * sizeof(octarine::particles::ParticleBlockHeight));
  Check(pWorldBytes > minParticleBytes, "ParticleWorld::GetEstimatedMemoryBytes covers SoA blocks + vertexScratch");

  auto& rq = registry.Set<RenderQueue>(RenderQueue(512U));
  const std::size_t rqBeforeSort = rq.GetEstimatedMemoryBytes();
  Check(rqBeforeSort >= 512U * sizeof(RenderKey), "RenderQueue::GetEstimatedMemoryBytes covers render_keys_");
  for (int i = 0; i < 16; ++i) {
    rq.EmplaceSprite(1U, static_cast<float>(i));
  }
  rq.Sort();
  Check(rq.GetEstimatedMemoryBytes() > rqBeforeSort,
        "RenderQueue::GetEstimatedMemoryBytes grows after Sort allocates permute/radix scratch");

  auto& tilemap = registry.Set<TilemapSystem>(TilemapSystem());
  Check(tilemap.LoadFromData(registry, BuildSyntheticTilemapData()), "TilemapSystem loaded synthetic tilemap");
  const auto tmMem = tilemap.GetEstimatedMemoryBytes();
  Check(tmMem.activeAndVariantMeshBytes > 0U, "TilemapSystem reports activeAndVariantMeshBytes > 0");
  CheckEq(tmMem.parsedCacheBytes, std::size_t{0U}, "TilemapSystem LoadFromData has parsedCacheBytes == 0");
  CheckEq(tmMem.TotalBytes(), tmMem.activeAndVariantMeshBytes + tmMem.parsedCacheBytes,
          "TilemapMemoryEstimate::TotalBytes matches sum");

  // Also test CollectEngineStoreMemory template helper & custom game providers + extra entries.
  auto& assets = registry.Set<AssetManager>(AssetManager());
  if (renderer != nullptr) {
    const std::string pngPath = (tmpDir / "tex_16x8.png").string();
    assets.AddTexture(renderer, "asset_tex", pngPath);
  }
  const auto stores =
      octarine::CollectEngineStoreMemory<AssetManager, octarine::particles::ParticleWorld, RenderQueue, TilemapSystem>(
          registry);
  CheckEq(stores.particleWorldBytes, static_cast<std::uint64_t>(pWorld.GetEstimatedMemoryBytes()),
          "CollectEngineStoreMemory matches ParticleWorld bytes");
  CheckEq(stores.renderQueueBytes, static_cast<std::uint64_t>(rq.GetEstimatedMemoryBytes()),
          "CollectEngineStoreMemory matches RenderQueue bytes");
  CheckEq(stores.tilemapActiveAndVariantMeshBytes, static_cast<std::uint64_t>(tmMem.activeAndVariantMeshBytes),
          "CollectEngineStoreMemory matches TilemapSystem active mesh bytes");

  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table);
  lua.script("t = {}; for i = 1, 200 do t[i] = 'entry_' .. i end");

  octarine::MemoryReport::ClearProviders();
  octarine::MemoryReport::RegisterProvider("game_grids", [](std::vector<octarine::MemoryReportEntry>& out) {
    out.push_back(octarine::MemoryReportEntry{"SeparationGrid", "game", 16ULL * 1024ULL * 1024ULL, "16 MiB grid"});
  });
  const std::vector<octarine::MemoryReportEntry> extra{
      {"HazardGrid", "game", 4ULL * 1024ULL * 1024ULL, "4 MiB grid"},
  };

  const auto report = octarine::MemoryReport::Capture(&registry, lua.lua_state(), stores, extra);
  Check(report.hasEcsStats, "MemoryReport captured ECS stats");
  Check(report.ecs.chunkArenaBytes > 0U, "MemoryReport ECS chunkArenaBytes > 0");
  Check(report.luaGcBytes > 0U && report.luaGcKb > 0.0, "MemoryReport captured Lua GC heap > 0");
  CheckEq(report.customEntries.size(), std::size_t{2U}, "MemoryReport merged provider + extra custom entries");
  Check(report.accountedBytes >= (20ULL * 1024ULL * 1024ULL) + stores.particleWorldBytes + stores.renderQueueBytes,
        "MemoryReport accountedBytes includes custom game entries + engine stores");

  const nlohmann::json j = report.ToJson();
  Check(j.contains("process") && j.contains("ecs") && j.contains("engine_stores") && j.contains("lua") &&
            j.contains("custom_entries") && j.contains("summary"),
        "MemoryReport::ToJson contains all expected top-level sections");
  CheckEq(j["custom_entries"].size(), std::size_t{2U}, "MemoryReport JSON serializes 2 custom entries");
  CheckEq(j["custom_entries"][0]["name"].get<std::string>(), std::string("SeparationGrid"),
          "MemoryReport JSON preserves custom provider entry name");

  const std::string text = report.FormatText();
  Check(text.find("Octarine Memory Report") != std::string::npos, "FormatText includes header");
  Check(text.find("SeparationGrid") != std::string::npos, "FormatText includes provider entry");
  Check(text.find("HazardGrid") != std::string::npos, "FormatText includes extra entry");

  Check(octarine::MemoryReport::UnregisterProvider("game_grids"), "UnregisterProvider removes registered provider");
  Check(!octarine::MemoryReport::UnregisterProvider("game_grids"), "second UnregisterProvider returns false");
  octarine::MemoryReport::ClearProviders();
  registry.ValidateInvariants();

  assets.ClearAssets();
  if (renderer != nullptr) SDL_DestroyRenderer(renderer);
  if (surface != nullptr) SDL_DestroySurface(surface);
  std::filesystem::remove_all(tmpDir, ec);
}

void TestFrameAllocTracker() {
  std::cout << "[FrameAllocTracker] Aligned/nothrow new, threads, Top-20 ring, and Lua hook chaining\n";
  using octarine::FrameAllocTracker;

  FrameAllocTracker::Reset();
  FrameAllocTracker::SetWarmupFrames(0U);
  FrameAllocTracker::Enable(true);
  Check(FrameAllocTracker::IsEnabled(), "FrameAllocTracker::Enable(true) activates tracking");

  // 1. Test scalar, array, nothrow, sub-pointer aligned, and over-aligned allocations.
  FrameAllocTracker::BeginFrame(1U);
  {
    auto* scalar = new int(42);
    auto* arr = new int[32]{};
    auto* nt = new (std::nothrow) int(7);
    auto* ntArr = new (std::nothrow) char[64];

    // Sub-pointer alignment (2 bytes) verifies std::max(align, sizeof(void*)) before posix_memalign.
    void* subAligned = ::operator new(32U, std::align_val_t{2U});
    void* subAlignedNt = ::operator new(32U, std::align_val_t{2U}, std::nothrow);
    void* overAligned64 = ::operator new(256U, std::align_val_t{64U});
    void* overAligned128Nt = ::operator new(512U, std::align_val_t{128U}, std::nothrow);
    void* overAlignedArr = ::operator new[](256U, std::align_val_t{64U}, std::nothrow);

    Check(scalar != nullptr && arr != nullptr && nt != nullptr && ntArr != nullptr,
          "scalar/array/nothrow operator new succeed");
    Check(subAligned != nullptr && subAlignedNt != nullptr, "sub-pointer align_val_t{2} new & nothrow succeed");
    Check(overAligned64 != nullptr && (reinterpret_cast<std::uintptr_t>(overAligned64) % 64U == 0U),
          "align_val_t{64} returns 64-byte aligned pointer");
    Check(overAligned128Nt != nullptr && (reinterpret_cast<std::uintptr_t>(overAligned128Nt) % 128U == 0U),
          "align_val_t{128} nothrow returns 128-byte aligned pointer");
    Check(overAlignedArr != nullptr && (reinterpret_cast<std::uintptr_t>(overAlignedArr) % 64U == 0U),
          "array align_val_t{64} nothrow returns 64-byte aligned pointer");

    ::operator delete[](overAlignedArr, std::align_val_t{64U}, std::nothrow);
    ::operator delete(overAligned128Nt, std::align_val_t{128U}, std::nothrow);
#if defined(__cpp_sized_deallocation)
    ::operator delete(overAligned64, 256U, std::align_val_t{64U});
#else
    ::operator delete(overAligned64, std::align_val_t{64U});
#endif
    ::operator delete(subAlignedNt, std::align_val_t{2U}, std::nothrow);
#if defined(__cpp_sized_deallocation)
    ::operator delete(subAligned, 32U, std::align_val_t{2U});
#else
    ::operator delete(subAligned, std::align_val_t{2U});
#endif
    delete[] ntArr;
    delete nt;
    delete[] arr;
    delete scalar;
  }
  FrameAllocTracker::EndFrame(1.5, nullptr);

#if !defined(OCTARINE_TEST_HAS_SANITIZER)
  const auto summaryAfter1 = FrameAllocTracker::GetSummary();
  CheckEq(summaryAfter1.totalFrames, std::uint64_t{1U}, "recorded 1 frame");
  Check(summaryAfter1.totalCppAllocs >= 9U, "tracked all 9 scalar/array/aligned/nothrow allocations");
  Check(summaryAfter1.totalCppDeallocs >= 9U, "tracked all 9 matching deallocations");
  Check(summaryAfter1.totalCppBytes >= 1024U, "tracked allocated C++ bytes >= 1024");
#endif

  // 2. Multi-threaded allocations merged cleanly at frame boundary without losing exited threads.
  FrameAllocTracker::BeginFrame(2U);
  {
    std::array<std::thread, 4> workers;
    for (auto& t : workers) {
      t = std::thread([]() {
        std::array<std::uint8_t*, 8> bufs{};
        for (std::size_t i = 0; i < bufs.size(); ++i) {
          bufs[i] = new std::uint8_t[128];
          volatile std::uint8_t* slot = bufs[i];
          *slot = static_cast<std::uint8_t>(i);
        }
        for (std::uint8_t* buf : bufs) {
          delete[] buf;
        }
      });
    }
    for (auto& t : workers) {
      t.join();
    }
  }
  FrameAllocTracker::EndFrame(2.5, nullptr);

#if !defined(OCTARINE_TEST_HAS_SANITIZER)
  const auto spikesMt = FrameAllocTracker::GetTopSpikeFrames();
  bool foundFrame2 = false;
  for (const auto& s : spikesMt) {
    if (s.frameIndex == 2U) {
      foundFrame2 = true;
      Check(s.cppAllocs >= 32U, "multi-thread frame merged >= 32 worker allocations after thread exit");
    }
  }
  Check(foundFrame2, "multi-thread frame recorded in spike ring");
#endif

  // 3. Top-20 allocation spike ring ordering and fixed capacity across 35 frames.
  FrameAllocTracker::Reset();
  FrameAllocTracker::SetWarmupFrames(5U);
  for (std::uint64_t f = 1U; f <= 35U; ++f) {
    FrameAllocTracker::BeginFrame(f);
    std::vector<int*> ptrs;
    const auto nAllocs = static_cast<std::size_t>(f);
    ptrs.reserve(nAllocs);
    for (std::size_t i = 0U; i < nAllocs; ++i) {
      ptrs.push_back(new int[16]{});
    }
    for (int* p : ptrs) {
      delete[] p;
    }
    FrameAllocTracker::EndFrame(static_cast<double>(f) * 0.1, nullptr);
  }

  const auto summary35 = FrameAllocTracker::GetSummary();
  CheckEq(summary35.totalFrames, std::uint64_t{35U}, "recorded 35 frames");
  CheckEq(summary35.warmupFramesSkipped, std::uint64_t{5U}, "warmup skipped 5 frames");
  CheckEq(summary35.steadyFrames, std::uint64_t{30U}, "steady state measured 30 frames");

  const auto top20 = FrameAllocTracker::GetTopSpikeFrames();
  CheckEq(top20.size(), FrameAllocTracker::kTopSpikeCapacity, "Top-20 spike ring caps strictly at 20 entries");
  bool sortedDesc = true;
  for (std::size_t i = 1U; i < top20.size(); ++i) {
    const std::uint64_t prevTot = top20[i - 1U].cppAllocs + top20[i - 1U].luaAllocs;
    const std::uint64_t curTot = top20[i].cppAllocs + top20[i].luaAllocs;
    if (prevTot < curTot) {
      sortedDesc = false;
    }
  }
  Check(sortedDesc, "Top-20 spike frames are sorted descending by allocation count");
#if !defined(OCTARINE_TEST_HAS_SANITIZER)
  CheckEq(top20.front().frameIndex, std::uint64_t{35U}, "Top-1 spike frame is frame #35 (most allocations)");
#endif

  // 4. Chain-safe lua_setallocf wrapper + LuaTableSaveCodec ScopedLuaAllocLimit chaining.
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table, sol::lib::string);
  lua_State* L = lua.lua_state();

  void* origUd = nullptr;
  const lua_Alloc origAlloc = lua_getallocf(L, &origUd);
  FrameAllocTracker::InstallLuaHook(L);
  void* hookedUd = nullptr;
  const lua_Alloc hookedAlloc = lua_getallocf(L, &hookedUd);
  Check(hookedAlloc != origAlloc, "InstallLuaHook replaces lua_Alloc with chain-safe wrapper");

  // Re-installing is an idempotent no-op.
  FrameAllocTracker::InstallLuaHook(L);
  void* hookedUd2 = nullptr;
  Check(lua_getallocf(L, &hookedUd2) == hookedAlloc && hookedUd2 == hookedUd, "double InstallLuaHook is idempotent");

  FrameAllocTracker::Reset();
  FrameAllocTracker::BeginFrame(100U);
  {
    // Trigger ReadLuaTableFallbackSandbox (which installs ScopedLuaAllocLimit on top of our hook!).
    // Expression `1 + 2` is rejected by pure-literal deserializer and falls back to the Lua sandbox.
    octarine::LuaTableSaveCodecOptions opts{};
    opts.allowSandboxFallback = true;
    opts.fallbackAllocLimitBytes = 4ULL * 1024ULL * 1024ULL;
    const octarine::LuaTableSaveCodec codec(L, opts);
    sol::table decoded;
    octarine::SaveErrorCode code = octarine::SaveErrorCode::Ok;
    std::string errMsg;
    const bool ok = codec.DecodeWithCode("return { score = 1 + 2, tag = 'chained_alloc' }\n", decoded, code, errMsg);
    Check(ok, "LuaTableSaveCodec sandbox fallback succeeds while FrameAllocTracker Lua hook is active");
    if (ok) {
      CheckEq(decoded.get_or("score", 0), 3, "decoded sandbox table score == 3");
    }

    // Also verify tight ScopedLuaAllocLimit rejection still works and restores our hook cleanly.
    octarine::LuaTableSaveCodecOptions tightOpts{};
    tightOpts.allowSandboxFallback = true;
    tightOpts.fallbackAllocLimitBytes = 32U;
    const octarine::LuaTableSaveCodec tightCodec(L, tightOpts);
    sol::table unusedTbl;
    const bool rejected =
        !tightCodec.DecodeWithCode("return { a = {1,2,3,4,5,6,7,8,9,10} }\n", unusedTbl, code, errMsg);
    Check(rejected, "tight ScopedLuaAllocLimit still rejects over-budget sandbox chunk under chained hook");
  }
  // Confirm our Lua hook survived ScopedLuaAllocLimit unwinding intact!
  void* postCodecUd = nullptr;
  Check(lua_getallocf(L, &postCodecUd) == hookedAlloc && postCodecUd == hookedUd,
        "ScopedLuaAllocLimit restored FrameAllocTracker lua_Alloc hook cleanly");

  // Trigger fresh Lua allocations after codec to prove tracking continues uninterrupted.
  lua.script("local arr = {}; for i = 1, 256 do arr[i] = 'lua_alloc_' .. i end");
  FrameAllocTracker::EndFrame(3.25, L);

  const auto luaSummary = FrameAllocTracker::GetSummary();
  Check(luaSummary.totalLuaAllocs > 0U, "Lua hook tracked luaAllocs > 0 across sandbox + script");
  Check(luaSummary.totalLuaBytes > 0U, "Lua hook tracked luaBytes > 0");
  Check(luaSummary.peakLuaHeapKb > 0.0, "EndFrame captured peakLuaHeapKb > 0");

  // Verify JSON export parses cleanly via nlohmann::json.
  const std::string jsonText = FrameAllocTracker::ToJsonString();
  const nlohmann::json parsedJson = nlohmann::json::parse(jsonText);
  Check(parsedJson.contains("summary") && parsedJson.contains("top_spike_frames"),
        "FrameAllocTracker JSON contains summary and top_spike_frames");
  CheckEq(parsedJson["summary"]["total_frames"].get<std::uint64_t>(), std::uint64_t{1U},
          "FrameAllocTracker JSON summary total_frames matches");
  Check(!parsedJson["top_spike_frames"].empty(), "FrameAllocTracker JSON top_spike_frames non-empty");

  const std::filesystem::path tmpJson = std::filesystem::temp_directory_path() / "octarine_frame_alloc_report.json";
  Check(FrameAllocTracker::DumpJson(tmpJson.string()), "FrameAllocTracker::DumpJson writes JSON file");
  std::error_code ec;
  Check(std::filesystem::exists(tmpJson, ec) && std::filesystem::file_size(tmpJson, ec) > 20U,
        "dumped allocation JSON file exists and is non-empty");
  std::filesystem::remove(tmpJson, ec);

  FrameAllocTracker::UninstallLuaHook(L);
  void* restoredUd = nullptr;
  Check(lua_getallocf(L, &restoredUd) == origAlloc && restoredUd == origUd,
        "UninstallLuaHook restored original lua_Alloc cleanly");

  FrameAllocTracker::Enable(false);
  Check(!FrameAllocTracker::IsEnabled(), "FrameAllocTracker::Enable(false) disables tracking");
}

void TestFrameAllocEnvSummaryAndOverloads() {
  std::cout << "[FrameAllocTracker: env config, FormatSummary, DumpOnShutdown & aligned/nothrow new]\n";
  using octarine::FrameAllocTracker;

  FrameAllocTracker::Enable(false);
  FrameAllocTracker::Reset();
  FrameAllocTracker::SetOutputPath("");
  FrameAllocTracker::DumpOnShutdown();  // disabled + 0 frames -> safe no-op
  FrameAllocTracker::InstallLuaHook(nullptr);
  FrameAllocTracker::UninstallLuaHook(nullptr);
  FrameAllocTracker::BeginFrame(0U);
  FrameAllocTracker::EndFrame(1.0, nullptr);
  CheckEq(FrameAllocTracker::GetSummary().totalFrames, std::uint64_t{0U},
          "disabled tracker ignores BeginFrame/EndFrame");

  const std::filesystem::path envOutDir = std::filesystem::temp_directory_path() / "octarine_alloc_env_test";
  const std::filesystem::path envJson = envOutDir / "nested" / "alloc_shutdown.json";
  std::error_code ec;
  std::filesystem::remove_all(envOutDir, ec);

  {
    const ScopedEnvVar traceEnv("OCTARINE_ALLOC_TRACE", std::string("true"));
    const ScopedEnvVar outEnv("OCTARINE_ALLOC_TRACE_OUT", envJson.string());
    const ScopedEnvVar warmupEnv("OCTARINE_ALLOC_TRACE_WARMUP", std::string("1"));
    FrameAllocTracker::ConfigureFromEnv();
    Check(FrameAllocTracker::IsEnabled(), "ConfigureFromEnv enables tracker for OCTARINE_ALLOC_TRACE=true");
  }

  // EndFrame without BeginFrame is a no-op.
  FrameAllocTracker::EndFrame(1.0, nullptr);
  CheckEq(FrameAllocTracker::GetSummary().totalFrames, std::uint64_t{0U}, "EndFrame without BeginFrame is ignored");

  // Exercise nothrow + aligned + array operator new/delete overloads during tracked frames.
  struct alignas(64) OverAlignedBlock {
    std::array<std::uint64_t, 8> words{};
  };

  for (std::uint64_t f = 1U; f <= 3U; ++f) {
    FrameAllocTracker::BeginFrame(f);
    int* pNoThrow = new (std::nothrow) int(42);
    int* pArrNoThrow = new (std::nothrow) int[8]{};
    auto* pAligned = new OverAlignedBlock{};
    auto* pAlignedArr = new OverAlignedBlock[2]{};
    void* pAlignedNoThrow = ::operator new(64U, std::align_val_t{64U}, std::nothrow);
    void* pAlignedArrNoThrow = ::operator new[](128U, std::align_val_t{64U}, std::nothrow);
    ::operator delete(pNoThrow, std::nothrow);
    ::operator delete[](pArrNoThrow, std::nothrow);
    delete pAligned;
    delete[] pAlignedArr;
    ::operator delete(pAlignedNoThrow, std::align_val_t{64U}, std::nothrow);
    ::operator delete[](pAlignedArrNoThrow, std::align_val_t{64U}, std::nothrow);
    FrameAllocTracker::EndFrame(static_cast<double>(f) * 2.5, nullptr);
  }

  const std::string formatted = FrameAllocTracker::FormatSummary();
  Check(formatted.find("FrameAllocTracker: frames=3") != std::string::npos, "FormatSummary includes frame count");
  Check(formatted.find("worst_frame=#") != std::string::npos, "FormatSummary includes worst_frame");

  Check(!FrameAllocTracker::DumpJson(""), "DumpJson rejects empty path");
  FrameAllocTracker::DumpOnShutdown();
  Check(std::filesystem::exists(envJson, ec) && std::filesystem::file_size(envJson, ec) > 20U,
        "DumpOnShutdown wrote configured JSON path");

  // Unwritable path (existing directory) triggers warning branch gracefully.
  FrameAllocTracker::SetOutputPath(envOutDir.string());
  Check(!FrameAllocTracker::DumpJson(envOutDir.string()), "DumpJson returns false for existing directory path");
  FrameAllocTracker::DumpOnShutdown();

  std::filesystem::remove_all(envOutDir, ec);
  FrameAllocTracker::SetOutputPath("");
  FrameAllocTracker::Enable(false);
  FrameAllocTracker::Reset();
}

class MinimalMemoryBindingContext final : public LuaBindingContext {
 public:
  explicit MinimalMemoryBindingContext(Registry* registry) : registry_(registry) {}

  [[nodiscard]] Registry* GetRegistry() const override { return registry_; }
  [[nodiscard]] SDL_Renderer* GetRenderer() const override { return nullptr; }
  [[nodiscard]] EngineContext& GetContext() override { return registry_->Get<EngineContext>(); }
  void LoadScene(const std::string& /*scenePath*/) override {}
  void ReloadScene() override {}
  void StopScene() override {}
  void TrackSceneAssets(const std::vector<std::string>& /*assetIds*/) override {}
  [[nodiscard]] bool IsBakeMode() const override { return false; }
  void RecordBakeValidationFailures(int /*failures*/) override {}
  [[nodiscard]] std::string GetProjectPath() const override { return {}; }
  std::string GetSaveDataPath() override { return {}; }
  void RequestQuit() override {}

 private:
  Registry* registry_;
};

void TestPerformanceTrackerLiveMemory() {
  std::cout << "[PerformanceTracker] RefreshMemoryNow throttle bypass and GetLiveMemoryBytes\n";
  constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;
  std::uint64_t fakeRss = 100ULL * kMiB;
  int sampleCalls = 0;

  PerformanceTracker tracker([&]() {
    ++sampleCalls;
    return fakeRss;
  });
  CheckEq(tracker.GetStats().memoryBytes, std::uint64_t{0U}, "fresh tracker starts at 0 cached memoryBytes");

  // First RecordFrame triggers initial sample and arms the 0.5s throttle.
  tracker.RecordFrame(0.016F, 12U);
  CheckEq(sampleCalls, 1, "first RecordFrame samples memory once");
  CheckEq(tracker.GetStats().memoryBytes, 100ULL * kMiB, "first RecordFrame caches 100 MiB");
  CheckEq(tracker.GetStats().memoryMb, 100.0, "first RecordFrame caches 100.0 MiB");

  // Within the 0.5s window, RecordFrame stays throttled.
  fakeRss = 200ULL * kMiB;
  tracker.RecordFrame(0.016F, 12U);
  CheckEq(sampleCalls, 1, "second RecordFrame within 0.5s does not re-sample");
  CheckEq(tracker.GetStats().memoryBytes, 100ULL * kMiB, "throttled stats retain previous 100 MiB");

  // RefreshMemoryNow immediately bypasses the 0.5s throttle and updates cached stats.
  const std::uint64_t refreshed = tracker.RefreshMemoryNow();
  CheckEq(sampleCalls, 2, "RefreshMemoryNow immediately invokes sampler");
  CheckEq(refreshed, 200ULL * kMiB, "RefreshMemoryNow returns fresh 200 MiB");
  CheckEq(tracker.GetStats().memoryBytes, 200ULL * kMiB, "RefreshMemoryNow updates stats.memoryBytes");
  CheckEq(tracker.GetStats().memoryMb, 200.0, "RefreshMemoryNow updates stats.memoryMb");

  // RefreshMemoryNow resets the throttle window until another >= 0.5s elapses.
  fakeRss = 300ULL * kMiB;
  tracker.RecordFrame(0.016F, 12U);
  CheckEq(sampleCalls, 2, "RecordFrame right after RefreshMemoryNow remains throttled");
  CheckEq(tracker.GetStats().memoryBytes, 200ULL * kMiB, "stats stay at 200 MiB while throttled");

  tracker.RecordFrame(0.5F, 12U);
  CheckEq(sampleCalls, 3, "RecordFrame refreshes once >= 0.5s elapses");
  CheckEq(tracker.GetStats().memoryBytes, 300ULL * kMiB, "RecordFrame updates stats to 300 MiB after window");

  // Default sampler and static GetLiveMemoryBytes query live OS RSS.
  PerformanceTracker osTracker;
  const std::uint64_t osRefreshed = osTracker.RefreshMemoryNow();
  Check(osRefreshed > 0U, "default PerformanceTracker::RefreshMemoryNow reads OS RSS > 0");
  CheckEq(osTracker.GetStats().memoryBytes, osRefreshed, "osTracker stats.memoryBytes matches RefreshMemoryNow");
  Check(PerformanceTracker::GetLiveMemoryBytes() > 0U, "PerformanceTracker::GetLiveMemoryBytes reads OS RSS > 0");
}

void TestLuaGetMemoryUsageBinding() {
  std::cout << "[Lua get_memory_usage] cached default and live=true OS query\n";
  sol::state lua;
  lua.open_libraries(sol::lib::base);
  Registry registry;
  MinimalMemoryBindingContext bindingCtx(&registry);
  LuaModuleBinding<GameModule>::install(lua, bindingCtx);

  // Without EngineContext / perfStats attached: default returns 0, live=true reads OS RSS.
  CheckEq(lua.script("return get_memory_usage()").get<std::uint64_t>(), std::uint64_t{0U},
          "get_memory_usage() returns 0 without perfStats");
  CheckEq(lua.script("return get_memory_usage(false)").get<std::uint64_t>(), std::uint64_t{0U},
          "get_memory_usage(false) returns 0 without perfStats");
  CheckEq(lua.script("return get_memory_usage(nil)").get<std::uint64_t>(), std::uint64_t{0U},
          "get_memory_usage(nil) returns 0 without perfStats");
  Check(lua.script("return get_memory_usage(true)").get<std::uint64_t>() > 0U,
        "get_memory_usage(true) returns live OS RSS > 0 without perfStats");

  // With cached PerformanceStats attached: default/false/nil return cached value, live=true bypasses it.
  PerformanceStats cachedStats{};
  cachedStats.memoryBytes = 123456789ULL;
  EngineContext engineCtx{};
  engineCtx.perfStats = &cachedStats;
  registry.Set<EngineContext>(engineCtx);

  CheckEq(lua.script("return get_memory_usage()").get<std::uint64_t>(), cachedStats.memoryBytes,
          "get_memory_usage() returns cached perfStats.memoryBytes");
  CheckEq(lua.script("return get_memory_usage(false)").get<std::uint64_t>(), cachedStats.memoryBytes,
          "get_memory_usage(false) returns cached perfStats.memoryBytes");
  CheckEq(lua.script("return get_memory_usage(nil)").get<std::uint64_t>(), cachedStats.memoryBytes,
          "get_memory_usage(nil) returns cached perfStats.memoryBytes");
  const auto liveBytes = lua.script("return get_memory_usage(true)").get<std::uint64_t>();
  Check(liveBytes > 0U && liveBytes != cachedStats.memoryBytes,
        "get_memory_usage(true) bypasses cached perfStats and returns live OS RSS");

  // Non-boolean arg falls back safely via pcall/sol::optional without crashing.
  const sol::protected_function_result nonBoolRes = lua.safe_script("return pcall(get_memory_usage, 'bad')");
  Check(nonBoolRes.valid(), "get_memory_usage with non-boolean arg executes safely under pcall");
}

void TestSceneLoaderClearRunsLuaGc() {
  std::cout << "[SceneLoader] clearSceneEntities runs full Lua GC sweep and handles null Lua state\n";
  // 1. Active Lua state: dead scene table held only by ScriptComponent is collected on StopScene().
  {
    sol::state lua;
    lua.open_libraries(sol::lib::base, sol::lib::table);
    Registry registry;
    SceneLoader loader(&registry, lua);

    lua.script(R"LUA(
      weak_scene_refs = setmetatable({}, { __mode = "v" })
      gc_finalizer_hits = 0
      function make_scene_script_table()
        local marker = { payload = "scene_only_marker" }
        local fin = setmetatable({}, {
          __gc = function()
            gc_finalizer_hits = gc_finalizer_hits + 1
          end,
        })
        weak_scene_refs.marker = marker
        return { marker = marker, fin = fin }
      end
    )LUA");

    const Entity e = registry.CreateEntity();
    sol::table sceneTbl = lua["make_scene_script_table"]();
    registry.AddComponent(e, ScriptComponent(sceneTbl));
    sceneTbl = sol::lua_nil;  // Only ScriptComponent roots the table now.

    Check(lua.script("return weak_scene_refs.marker ~= nil").get<bool>(),
          "scene marker stays alive while ScriptComponent entity exists");
    CheckEq(lua["gc_finalizer_hits"].get<int>(), 0, "finalizer has not run before StopScene");

    loader.StopScene();

    CheckEq(registry.GetUserEntityCount(), std::size_t{0U}, "StopScene clears user entities");
    Check(lua.script("return weak_scene_refs.marker == nil").get<bool>(),
          "clearSceneEntities full Lua GC sweep collects dead scene tables immediately");
    CheckEq(lua["gc_finalizer_hits"].get<int>(), 1,
            "clearSceneEntities full Lua GC sweep invokes dead scene __gc finalizers");

    // Repeated StopScene (idempotent shutdown path) and deferred FlushPendingSceneLoad path.
    loader.StopScene();
    loader.FlushPendingSceneLoad();
    loader.StopScene();
    loader.FlushPendingSceneLoad();
    Check(!loader.IsSceneRunning(), "repeated and deferred StopScene remain safe and idempotent");
  }

  // 2. Bare sol::state (no Lua stdlibs opened, matching early Game::Destroy() before Setup())
  //    and null Registry* both tear down without crashing.
  {
    sol::state bareLua;
    Registry registry;
    const Entity e = registry.CreateEntity();
    registry.AddComponent(e, PositionComponent{glm::vec2{4.0F, 8.0F}});
    SceneLoader bareLoader(&registry, bareLua);
    bareLoader.StopScene();
    CheckEq(registry.GetUserEntityCount(), std::size_t{0U},
            "SceneLoader::StopScene clears entities and runs lua_gc safely on bare sol::state");

    SceneLoader nullRegistryLoader(nullptr, bareLua);
    nullRegistryLoader.StopScene();
    Check(!nullRegistryLoader.IsSceneRunning(), "SceneLoader::StopScene is safe when registry is null");
  }
}

void TestMemoryReportCustomProviders() {
  std::cout << "[MemoryReport] Custom provider accounting (renderer_render_targets), JSON, text, and clamp\n";
  octarine::MemoryReport::ClearProviders();

  const auto baseline = octarine::MemoryReport::Capture(nullptr, nullptr);
  CheckEq(baseline.customEntries.size(), std::size_t{0U}, "baseline capture has 0 custom entries");

  constexpr std::uint64_t kRtBytes = 12ULL * 1024ULL * 1024ULL;
  octarine::MemoryReport::RegisterProvider("renderer_render_targets",
                                           [](std::vector<octarine::MemoryReportEntry>& out) {
                                             out.push_back(octarine::MemoryReportEntry{
                                                 "renderer_render_targets",
                                                 "engine_renderer",
                                                 kRtBytes,
                                                 "scene+post+bloom RTs",
                                             });
                                           });

  const auto withRt = octarine::MemoryReport::Capture(nullptr, nullptr);
  CheckEq(withRt.customEntries.size(), std::size_t{1U}, "capture includes registered renderer_render_targets provider");
  CheckEq(withRt.accountedBytes, baseline.accountedBytes + kRtBytes,
          "accountedBytes adds renderer_render_targets provider bytes exactly");

  const nlohmann::json j = withRt.ToJson();
  CheckEq(j["custom_entries"].size(), std::size_t{1U}, "ToJson custom_entries has 1 renderer entry");
  CheckEq(j["custom_entries"][0]["name"].get<std::string>(), std::string("renderer_render_targets"),
          "ToJson preserves renderer_render_targets name");
  CheckEq(j["custom_entries"][0]["category"].get<std::string>(), std::string("engine_renderer"),
          "ToJson preserves engine_renderer category");
  CheckEq(j["custom_entries"][0]["bytes"].get<std::uint64_t>(), kRtBytes, "ToJson preserves exact bytes");
  CheckEq(j["summary"]["accounted_bytes"].get<std::uint64_t>(), withRt.accountedBytes,
          "ToJson summary.accounted_bytes matches snapshot accountedBytes");

  const std::string text = withRt.FormatText();
  Check(text.find("renderer_render_targets [engine_renderer]") != std::string::npos,
        "FormatText renders renderer_render_targets with category");
  Check(text.find("scene+post+bloom RTs") != std::string::npos, "FormatText renders provider detail");

  // Re-registering the same provider name replaces in place without duplicating entries,
  // and accountedBytes exceeding process RSS clamps unaccountedRssBytes cleanly to 0.
  constexpr std::uint64_t kHugeBytes = 1024ULL * 1024ULL * 1024ULL * 1024ULL;
  octarine::MemoryReport::RegisterProvider("renderer_render_targets",
                                           [](std::vector<octarine::MemoryReportEntry>& out) {
                                             out.push_back(octarine::MemoryReportEntry{
                                                 "renderer_render_targets",
                                                 "engine_renderer",
                                                 kHugeBytes,
                                                 "replaced provider",
                                             });
                                           });
  const auto replaced = octarine::MemoryReport::Capture(nullptr, nullptr);
  CheckEq(replaced.customEntries.size(), std::size_t{1U}, "re-registering provider name replaces without duplicating");
  CheckEq(replaced.unaccountedRssBytes, std::uint64_t{0U},
          "unaccountedRssBytes clamps to 0 when accountedBytes exceeds RSS");

  Check(octarine::MemoryReport::UnregisterProvider("renderer_render_targets"),
        "UnregisterProvider removes renderer_render_targets");
  octarine::MemoryReport::ClearProviders();
}

}  // namespace

int main() {
  try {
    Logger::Init();
    SDL_Init(0);
    TestSystemMemorySnapshot();
    TestStoreEstimatesAndMemoryReport();
    TestMemoryReportCustomProviders();
    TestPerformanceTrackerLiveMemory();
    TestLuaGetMemoryUsageBinding();
    TestSceneLoaderClearRunsLuaGc();
    TestFrameAllocTracker();
    TestFrameAllocEnvSummaryAndOverloads();
    SDL_Quit();
    return octarine::test::ReportSummary("MemoryAndAllocTest");
  } catch (const std::exception& ex) {
    std::cerr << "MemoryAndAllocTest unhandled exception: " << ex.what() << "\n";
    return 1;
  } catch (...) {
    std::cerr << "MemoryAndAllocTest unhandled unknown exception\n";
    return 1;
  }
}
