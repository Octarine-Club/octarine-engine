// Unit and integration tests for GPU & renderer performance tooling:
// - SDL_GPU debug-mode and verbose logging default decision logic
// - --gpu-size WxH strict validation and live windowless offscreen SDL_GPU renderer
// - Post-process ablation env flag parsing and test override lifecycle
// - RenderFrameStats / RenderQueueStats aggregation and profiling counters
// - EngineContext::RenderTimingSnapshot defaults and FrameLoop::Render updates

#include <SDL3/SDL.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <sol/sol.hpp>
#include <string>
#include <vector>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#include <objc/message.h>
#include <objc/runtime.h>

#include <array>
#include <unordered_map>
#endif
#endif

#include "Components/ViewportInfo.h"
#include "ECS/Registry.h"
#include "Engine/EngineContext.h"
#include "Engine/EngineRuntime.h"
#include "Engine/FrameLoop.h"
#include "EventBus/EventBus.h"
#include "Game/Game.h"
#include "Game/GameConfig.h"
#include "General/BlendMode.h"
#include "General/MemoryReport.h"
#include "General/PerfUtils.h"
#include "Renderer/MaterialRegistry.h"
#include "Renderer/RenderQueue.h"
#include "Renderer/RenderQueueStats.h"
#include "Renderer/Renderer.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/RenderTextSystem.h"
#include "TestHarness.h"

using octarine::BlendMode;
using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

void TestGpuDebugModeDecisionLogic() {
  std::cout << "[GPU Debug Mode: SDL_GPU debug-mode and verbose default decision logic]\n";

  // Release / Profile (non-shipped, NDEBUG): debug mode MUST default to false.
  Check(!EngineRuntime::ShouldEnableGpuDebugMode(/*isDebugBuild=*/false, /*isShippedBuild=*/false, ""),
        "Release non-shipped defaults SDL_GPU debug mode to false");
  Check(!EngineRuntime::ShouldEnableGpuDebugMode(/*isDebugBuild=*/false, /*isShippedBuild=*/false, "0"),
        "Release non-shipped with env=0 stays false");
  Check(!EngineRuntime::ShouldEnableGpuDebugMode(/*isDebugBuild=*/false, /*isShippedBuild=*/false, "false"),
        "Release non-shipped with env=false stays false");
  Check(!EngineRuntime::ShouldEnableGpuDebugMode(/*isDebugBuild=*/false, /*isShippedBuild=*/false, "garbage"),
        "Release non-shipped with unrecognized env stays false");
  Check(EngineRuntime::ShouldEnableGpuDebugMode(/*isDebugBuild=*/false, /*isShippedBuild=*/false, "1"),
        "Release non-shipped with OCTARINE_GPU_DEBUG=1 enables debug mode");
  Check(EngineRuntime::ShouldEnableGpuDebugMode(/*isDebugBuild=*/false, /*isShippedBuild=*/false, "true"),
        "Release non-shipped with OCTARINE_GPU_DEBUG=true enables debug mode");
  Check(EngineRuntime::ShouldEnableGpuDebugMode(/*isDebugBuild=*/false, /*isShippedBuild=*/false, "TRUE"),
        "Release non-shipped with OCTARINE_GPU_DEBUG=TRUE enables debug mode");

  // Debug (non-shipped, !NDEBUG): defaults true, can opt out via env=0/false.
  Check(EngineRuntime::ShouldEnableGpuDebugMode(/*isDebugBuild=*/true, /*isShippedBuild=*/false, ""),
        "Debug non-shipped defaults SDL_GPU debug mode to true");
  Check(EngineRuntime::ShouldEnableGpuDebugMode(/*isDebugBuild=*/true, /*isShippedBuild=*/false, "1"),
        "Debug non-shipped with env=1 stays true");
  Check(!EngineRuntime::ShouldEnableGpuDebugMode(/*isDebugBuild=*/true, /*isShippedBuild=*/false, "0"),
        "Debug non-shipped with env=0 disables debug mode");
  Check(!EngineRuntime::ShouldEnableGpuDebugMode(/*isDebugBuild=*/true, /*isShippedBuild=*/false, "FALSE"),
        "Debug non-shipped with env=FALSE disables debug mode");

  // Shipped builds: ALWAYS false regardless of debug flag or env override.
  Check(!EngineRuntime::ShouldEnableGpuDebugMode(/*isDebugBuild=*/false, /*isShippedBuild=*/true, ""),
        "Shipped Release defaults SDL_GPU debug mode to false");
  Check(!EngineRuntime::ShouldEnableGpuDebugMode(/*isDebugBuild=*/true, /*isShippedBuild=*/true, ""),
        "Shipped Debug still forces SDL_GPU debug mode to false");
  Check(!EngineRuntime::ShouldEnableGpuDebugMode(/*isDebugBuild=*/false, /*isShippedBuild=*/true, "1"),
        "Shipped ignores OCTARINE_GPU_DEBUG=1");
  Check(!EngineRuntime::ShouldEnableGpuDebugMode(/*isDebugBuild=*/true, /*isShippedBuild=*/true, "true"),
        "Shipped ignores OCTARINE_GPU_DEBUG=true");

  // Verbose logging decision.
  Check(!EngineRuntime::ShouldEnableGpuVerboseLogging(/*isShippedBuild=*/true),
        "Shipped build disables SDL_GPU verbose logging");
  Check(EngineRuntime::ShouldEnableGpuVerboseLogging(/*isShippedBuild=*/false),
        "Non-shipped build keeps SDL_GPU verbose logging enabled");
}

#ifndef OCTARINE_SHIPPED
void TestGpuOffscreenSizeParsing() {
  std::cout << "[Offscreen GPU: --gpu-size WxH strict validation]\n";
  int w = -1;
  int h = -1;

  Check(EngineRuntime::ParseGpuOffscreenSize("1280x800", w, h), "Parses 1280x800");
  CheckEq(w, 1280, "1280x800 width == 1280");
  CheckEq(h, 800, "1280x800 height == 800");

  Check(EngineRuntime::ParseGpuOffscreenSize("2256X1504", w, h), "Parses uppercase separator 2256X1504");
  CheckEq(w, 2256, "2256X1504 width == 2256");
  CheckEq(h, 1504, "2256X1504 height == 1504");

  Check(EngineRuntime::ParseGpuOffscreenSize("1x1", w, h), "Parses minimum 1x1");
  CheckEq(w, 1, "1x1 width == 1");
  CheckEq(h, 1, "1x1 height == 1");

  const std::string maxSpec =
      std::to_string(EngineRuntime::kMaxOffscreenGpuDim) + "x" + std::to_string(EngineRuntime::kMaxOffscreenGpuDim);
  Check(EngineRuntime::ParseGpuOffscreenSize(maxSpec, w, h), "Parses maximum kMaxOffscreenGpuDim");
  CheckEq(w, EngineRuntime::kMaxOffscreenGpuDim, "max width matches kMaxOffscreenGpuDim");
  CheckEq(h, EngineRuntime::kMaxOffscreenGpuDim, "max height matches kMaxOffscreenGpuDim");

  // Invalid specs must reject and leave outputs unmodified.
  const std::vector<std::string> invalidSpecs = {
      "",
      "1280",
      "x800",
      "1280x",
      "0x800",
      "1280x0",
      "0x0",
      "-1280x800",
      "1280x-800",
      "+1280x800",
      " 1280x800",
      "1280 x 800",
      "1280x800 ",
      "8193x800",
      "1280x8193",
      "16384x16384",
      "99999999999999999999x800",
      "1280x800x600",
      "1280.5x800",
      "abcxdef",
  };
  for (const auto& bad : invalidSpecs) {
    int keepW = 777;
    int keepH = 555;
    Check(!EngineRuntime::ParseGpuOffscreenSize(bad, keepW, keepH), "Rejects invalid --gpu-size '" + bad + "'");
    CheckEq(keepW, 777, "Failed parse preserves outWidth for '" + bad + "'");
    CheckEq(keepH, 555, "Failed parse preserves outHeight for '" + bad + "'");
  }
}

void TestPostProcessAblationParsing() {
  std::cout << "[Post-Process Ablation: env flag parsing and overrides]\n";
  Check(Renderer::ParseAblationEnvFlag("1"), "ParseAblationEnvFlag('1') == true");
  Check(Renderer::ParseAblationEnvFlag("true"), "ParseAblationEnvFlag('true') == true");
  Check(Renderer::ParseAblationEnvFlag("TRUE"), "ParseAblationEnvFlag('TRUE') == true");
  Check(Renderer::ParseAblationEnvFlag("True"), "ParseAblationEnvFlag('True') == true");
  Check(Renderer::ParseAblationEnvFlag("yes"), "ParseAblationEnvFlag('yes') == true");
  Check(Renderer::ParseAblationEnvFlag("YES"), "ParseAblationEnvFlag('YES') == true");
  Check(Renderer::ParseAblationEnvFlag("on"), "ParseAblationEnvFlag('on') == true");
  Check(Renderer::ParseAblationEnvFlag("ON"), "ParseAblationEnvFlag('ON') == true");

  Check(!Renderer::ParseAblationEnvFlag(""), "ParseAblationEnvFlag('') == false");
  Check(!Renderer::ParseAblationEnvFlag("0"), "ParseAblationEnvFlag('0') == false");
  Check(!Renderer::ParseAblationEnvFlag("false"), "ParseAblationEnvFlag('false') == false");
  Check(!Renderer::ParseAblationEnvFlag("no"), "ParseAblationEnvFlag('no') == false");
  Check(!Renderer::ParseAblationEnvFlag("off"), "ParseAblationEnvFlag('off') == false");
  Check(!Renderer::ParseAblationEnvFlag("2"), "ParseAblationEnvFlag('2') == false");
  Check(!Renderer::ParseAblationEnvFlag(" true"), "ParseAblationEnvFlag(' true') == false");

  const auto none = Renderer::ParsePostProcessAblations("", "0", "false");
  Check(!none.disableBloom && !none.disableWorldPost && !none.disableAccessPost, "All ablations off");

  const auto bloomOnly = Renderer::ParsePostProcessAblations("1", "", "");
  Check(bloomOnly.disableBloom && !bloomOnly.disableWorldPost && !bloomOnly.disableAccessPost, "Only bloom disabled");

  const auto worldOnly = Renderer::ParsePostProcessAblations("0", "true", "off");
  Check(!worldOnly.disableBloom && worldOnly.disableWorldPost && !worldOnly.disableAccessPost,
        "Only world post disabled");

  const auto accessOnly = Renderer::ParsePostProcessAblations("no", "0", "ON");
  Check(!accessOnly.disableBloom && !accessOnly.disableWorldPost && accessOnly.disableAccessPost,
        "Only access post disabled");

  const auto all = Renderer::ParsePostProcessAblations("1", "yes", "TRUE");
  Check(all.disableBloom && all.disableWorldPost && all.disableAccessPost, "All three ablations enabled");

  Renderer::SetPostProcessAblationsOverrideForTest(all);
  const auto active = Renderer::GetPostProcessAblations();
  Check(active.disableBloom && active.disableWorldPost && active.disableAccessPost,
        "GetPostProcessAblations honors test override");
  Renderer::SetPostProcessAblationsOverrideForTest(std::nullopt);
}
#endif

void TestRenderTimingSnapshotDefaultsAndUpdate() {
  std::cout << "[Render Timing: RenderTimingSnapshot defaults and FrameLoop::Render publication]\n";
  RenderTimingSnapshot snap{};
  CheckEq(snap.sortMs, 0.0, "Default RenderTimingSnapshot.sortMs == 0.0");
  CheckEq(snap.drawMs, 0.0, "Default RenderTimingSnapshot.drawMs == 0.0");
  CheckEq(snap.totalMs, 0.0, "Default RenderTimingSnapshot.totalMs == 0.0");

  snap.sortMs = 0.25;
  snap.drawMs = 1.50;
  snap.totalMs = 2.10;
  snap.Reset();
  CheckEq(snap.sortMs, 0.0, "Reset clears sortMs");
  CheckEq(snap.drawMs, 0.0, "Reset clears drawMs");
  CheckEq(snap.totalMs, 0.0, "Reset clears totalMs");

  EngineContext defaultCtx{};
  CheckEq(defaultCtx.renderTiming.sortMs, 0.0, "EngineContext default renderTiming.sortMs == 0.0");
  CheckEq(defaultCtx.renderTiming.drawMs, 0.0, "EngineContext default renderTiming.drawMs == 0.0");
  CheckEq(defaultCtx.renderTiming.totalMs, 0.0, "EngineContext default renderTiming.totalMs == 0.0");

  // Exercise FrameLoop::Render updating EngineContext::renderTiming when system timing is enabled.
  Registry reg;
  EventBus bus;
  Renderer renderer;
  EngineRuntime runtime;
  sol::state lua;
  Game game;
  game.SetHeadless(true);

  reg.Set<GameConfig>(GameConfig{});
  reg.Get<GameConfig>().GetEngineOptions().headless = true;
  reg.Set<EngineContext>(EngineContext{});
  reg.Set<RenderQueue>(RenderQueue(32));
  reg.Set<ViewportInfo>(ViewportInfo{});

  FrameLoop loop(&game, &reg, &bus, &renderer, &runtime, lua);

#ifndef OCTARINE_PROFILING
  reg.SetSystemTimingEnabled(false);
  reg.Get<EngineContext>().renderTiming = RenderTimingSnapshot{1.25, 2.5, 3.75};
  loop.Render(1.0F / 60.0F);
  CheckEq(reg.Get<EngineContext>().renderTiming.totalMs, 3.75,
          "With system timing disabled (non-profiling), FrameLoop::Render skips timing writes");
#endif

  reg.SetSystemTimingEnabled(true);
  reg.Get<EngineContext>().renderTiming = RenderTimingSnapshot{9.0, 9.0, 9.0};
  loop.Render(1.0F / 60.0F);
  const auto& updated = reg.Get<EngineContext>().renderTiming;
  Check(std::isfinite(updated.sortMs) && updated.sortMs >= 0.0, "Updated renderTiming.sortMs is finite and >= 0");
  Check(std::isfinite(updated.drawMs) && updated.drawMs >= 0.0, "Updated renderTiming.drawMs is finite and >= 0");
  Check(std::isfinite(updated.totalMs) && updated.totalMs >= 0.0 && updated.totalMs < 1000.0,
        "Updated renderTiming.totalMs reflects real headless render duration");
}

void TestRenderFrameStatsAndRenderQueueStatsAggregation() {
  std::cout << "[Render Stats: RenderFrameStats / RenderQueueStats aggregation and overdraw math]\n";
#if !defined(OCTARINE_SHIPPED) || defined(OCTARINE_PROFILING)
  RenderFrameStats stats{};
  CheckEq(stats.sdlDrawGeometry, std::uint64_t{0}, "Default sdlDrawGeometry == 0");
  CheckEq(stats.sdlDrawTexture, std::uint64_t{0}, "Default sdlDrawTexture == 0");
  CheckEq(stats.sdlDrawLines, std::uint64_t{0}, "Default sdlDrawLines == 0");
  CheckEq(stats.maxVertsSplits, std::uint64_t{0}, "Default maxVertsSplits == 0");
  CheckEq(stats.rtSwitches, std::uint64_t{0}, "Default rtSwitches == 0");
  CheckEq(stats.rtClears, std::uint64_t{0}, "Default rtClears == 0");
  CheckEq(stats.fullscreenPasses, std::uint64_t{0}, "Default fullscreenPasses == 0");
  CheckEq(stats.gpuStateBinds, std::uint64_t{0}, "Default gpuStateBinds == 0");
  CheckEq(stats.gpuStateRebuilds, std::uint64_t{0}, "Default gpuStateRebuilds == 0");
  CheckEq(stats.uboUploads, std::uint64_t{0}, "Default uboUploads == 0");
  CheckEq(stats.uboUploadBytes, std::uint64_t{0}, "Default uboUploadBytes == 0");
  CheckEq(stats.textTexCreates, std::uint64_t{0}, "Default textTexCreates == 0");
  CheckEq(stats.textTexBytes, std::uint64_t{0}, "Default textTexBytes == 0");
  CheckEq(stats.estimatedOverdrawX100, std::uint64_t{0}, "Default estimatedOverdrawX100 == 0");

  CheckEq(RenderFrameStats::ComputeEstimatedOverdrawX100(0.0, 1280, 800), std::uint64_t{0},
          "Zero covered pixels gives 0 overdraw");
  CheckEq(RenderFrameStats::ComputeEstimatedOverdrawX100(1024000.0, 0, 800), std::uint64_t{0},
          "Invalid targetWidth gives 0 overdraw");
  CheckEq(RenderFrameStats::ComputeEstimatedOverdrawX100(std::numeric_limits<double>::quiet_NaN(), 1280, 800),
          std::uint64_t{0}, "NaN covered area gives 0 overdraw");
  CheckEq(RenderFrameStats::ComputeEstimatedOverdrawX100(1280.0 * 800.0, 1280, 800), std::uint64_t{100},
          "1.0x full screen coverage gives 100");
  CheckEq(RenderFrameStats::ComputeEstimatedOverdrawX100(8.75 * 1280.0 * 800.0, 1280, 800), std::uint64_t{875},
          "8.75x full screen coverage gives 875");
  CheckEq(RenderFrameStats::ComputeEstimatedOverdrawX100(3.0 * 640.0 * 400.0, 1280, 800), std::uint64_t{75},
          "3 half-res bloom passes give 75 (0.75x)");

  stats.sdlDrawGeometry = 12;
  stats.uboUploadBytes = 256;
  stats.Reset();
  CheckEq(stats.sdlDrawGeometry, std::uint64_t{0}, "Reset clears sdlDrawGeometry");
  CheckEq(stats.uboUploadBytes, std::uint64_t{0}, "Reset clears uboUploadBytes");
#endif

  // Verify all 10 RenderQueueStats fields on a mixed workload.
  RenderQueue rq(64);
  auto* texA = reinterpret_cast<SDL_Texture*>(0x1000);
  auto* texB = reinterpret_cast<SDL_Texture*>(0x2000);
  const std::uint8_t clip1 = rq.RegisterClipRect(SDL_Rect{0, 0, 64, 64});

  for (int i = 0; i < 4; ++i) {
    auto& sp = rq.EmplaceSprite(0, 0.0F, texA, BlendMode::Blend, 0, 0);
    sp.texture = texA;
    sp.blendMode = SDL_BLENDMODE_BLEND;
    sp.destW = 16.0F;
    sp.destH = 16.0F;
  }
  {
    auto& sp = rq.EmplaceSprite(0, 0.0F, texB, BlendMode::Add, clip1, 2);
    sp.texture = texB;
    sp.blendMode = SDL_BLENDMODE_ADD;
    sp.destW = 16.0F;
    sp.destH = 16.0F;
  }
  {
    auto& line = rq.EmplaceLine(1, 0.0F, nullptr, BlendMode::Blend, 0, 0);
    line.start = {0.0F, 0.0F};
    line.end = {32.0F, 0.0F};
    line.thickness = 1.0F;
    line.blendMode = SDL_BLENDMODE_BLEND;
  }
  rq.Sort();
  const RenderQueueStats qStats = AnalyzeRenderQueue(rq, 1.0F);
  CheckEq(qStats.commandCount, std::size_t{6}, "6 commands analyzed");
  CheckEq(qStats.drawBatches, std::size_t{3}, "3 draw batches (texA sprites, texB/mat2 sprite, hairline line)");
  Check(qStats.textureSwitches >= 2U, "Texture switches tracked across texA -> texB -> untextured line");
  Check(qStats.blendSwitches >= 2U, "Blend switches tracked across Blend -> Add -> Blend");
  Check(qStats.clipSwitches >= 2U, "Clip switches tracked across clip0 -> clip1 -> clip0");
  Check(qStats.materialSwitches >= 2U, "Material switches tracked across mat0 -> mat2 -> mat0");
  CheckEq(qStats.topologySwitches, std::size_t{1}, "1 topology switch (Triangles -> Lines)");
  CheckEq(qStats.totalVertices, std::size_t{22}, "5 quads (20 verts) + 1 hairline line (2 verts) == 22");
  CheckEq(qStats.totalIndices, std::size_t{30}, "5 quads (30 indices) + 1 hairline line (0 indices) == 30");
  Check(std::abs(qStats.keysPerBatch - 2.0) < 1e-6, "6 commands / 3 batches == 2.0 keysPerBatch");

  // Software renderer draw exercise (and live RenderFrameStats assertions when OCTARINE_PROFILING is ON).
  SDL_Surface* surf = SDL_CreateSurface(128, 64, SDL_PIXELFORMAT_RGBA32);
  SDL_Renderer* swRen = (surf != nullptr) ? SDL_CreateSoftwareRenderer(surf) : nullptr;
  Check(swRen != nullptr, "Created software SDL_Renderer for RenderFrameStats test");
  if (swRen != nullptr) {
    Renderer renderer;
    Check(renderer.CreateScene(swRen, 128, 64), "Renderer::CreateScene(128, 64) succeeded");

    // 15,001 squares = 60,004 verts -> triggers exactly 1 kMaxBatchVerts (60,000) split!
    RenderQueue splitQueue(15010);
    for (int i = 0; i < 15001; ++i) {
      auto& sq = splitQueue.EmplaceSquare(0, 0.0F);
      sq.destRect = {0.0F, 0.0F, 16.0F, 16.0F};
      sq.color = {120, 180, 220, 255};
      sq.blendMode = SDL_BLENDMODE_BLEND;
    }
    auto& ln = splitQueue.EmplaceLine(1, 0.0F);
    ln.start = {0.0F, 0.0F};
    ln.end = {64.0F, 0.0F};
    ln.thickness = 1.0F;
    ln.color = {255, 255, 255, 255};
    splitQueue.Sort();

    renderer.BeginScene(swRen);
    renderer.DrawQueue(splitQueue, swRen);
    renderer.EndScene(swRen, true);
    const SDL_FRect dest{0.0F, 0.0F, 128.0F, 64.0F};
    renderer.CompositeSceneToWindow(swRen, &dest);

#ifdef OCTARINE_PROFILING
    renderer.FinalizeFrameStats();
    const RenderFrameStats& live = renderer.GetFrameStats();
    CheckEq(live.maxVertsSplits, std::uint64_t{1}, "15,001 squares (60,004 verts) records 1 maxVertsSplits");
    CheckEq(live.sdlDrawGeometry, std::uint64_t{2}, "2 SDL_RenderGeometry calls after 60k split");
    CheckEq(live.sdlDrawLines, std::uint64_t{1}, "1 SDL_RenderLine call for hairline");
    CheckEq(live.sdlDrawTexture, std::uint64_t{1}, "1 SDL_RenderTexture call for CompositeSceneToWindow");
    CheckEq(live.rtSwitches, std::uint64_t{2}, "2 RT switches (BeginScene + EndScene)");
    CheckEq(live.rtClears, std::uint64_t{2}, "2 RT clears (BeginScene + EndScene)");
    CheckEq(live.fullscreenPasses, std::uint64_t{1}, "1 fullscreen pass (CompositeSceneToWindow)");
    Check(live.estimatedOverdrawX100 > 100U, "Estimated overdraw reflects squares + composite");

    TextRenderCache textCache;
    textCache.RecordTexCreate(128.0F, 32.0F);
    textCache.RecordTexCreate(64.0F, 16.0F);
    CheckEq(textCache.FrameTexCreates(), std::uint64_t{2}, "TextRenderCache tracks 2 created textures");
    CheckEq(textCache.FrameTexBytes(), std::uint64_t{(128ULL * 32ULL + 64ULL * 16ULL) * 4ULL},
            "TextRenderCache tracks exact RGBA32 byte total");
    textCache.ResetFrameStats();
    CheckEq(textCache.FrameTexCreates(), std::uint64_t{0}, "TextRenderCache::ResetFrameStats zeroes creates");
    CheckEq(textCache.FrameTexBytes(), std::uint64_t{0}, "TextRenderCache::ResetFrameStats zeroes bytes");
#endif

    renderer.DestroyScene();
    SDL_DestroyRenderer(swRen);
  }
  if (surf != nullptr) {
    SDL_DestroySurface(surf);
  }
}

#ifndef OCTARINE_SHIPPED
struct RgbaPixel {
  Uint8 r = 0;
  Uint8 g = 0;
  Uint8 b = 0;
  Uint8 a = 0;
};

bool ReadScenePixelAt(SDL_Renderer* sdlRen, SDL_Texture* sceneTex, const int x, const int y, RgbaPixel& out) {
  SDL_SetRenderTarget(sdlRen, sceneTex);
  SDL_Surface* surf = SDL_RenderReadPixels(sdlRen, nullptr);
  if (surf == nullptr) return false;
  const bool ok = SDL_ReadSurfacePixel(surf, x, y, &out.r, &out.g, &out.b, &out.a);
  SDL_DestroySurface(surf);
  return ok;
}

RenderQueue BuildWorldHudSplitQueue(const SDL_Color worldColor, const SDL_Color hudColor) {
  RenderQueue rq(16);
  auto& worldSq = rq.EmplaceSquare(10, 0.0F);
  worldSq.destRect = {32.0F, 32.0F, 64.0F, 64.0F};
  worldSq.color = worldColor;
  auto& hudSq = rq.EmplaceSquare(100, 0.0F);
  hudSq.destRect = {160.0F, 32.0F, 48.0F, 48.0F};
  hudSq.color = hudColor;
  rq.Sort();
  return rq;
}

void VerifyFusedBloomAblationsAndFallback(EngineRuntime& runtime, Renderer& renderer, MaterialRegistry& matReg,
                                          const MaterialRegistry::MaterialId tintMat,
                                          const MaterialRegistry::MaterialId compMat,
                                          const MaterialRegistry::MaterialId fusedWorldMat,
                                          const RenderQueue& splitRq) {
  auto* sdlRen = runtime.SdlRenderer();

  // 1. OCTARINE_DISABLE_BLOOM=1 must bind 1x1 opaque black fallback at extra slot 0 without GPU errors.
  Renderer::PostProcessAblationFlags ablateBloom{};
  ablateBloom.disableBloom = true;
  Renderer::SetPostProcessAblationsOverrideForTest(ablateBloom);
  renderer.BeginScene(sdlRen);
  renderer.DrawQueue(splitRq, sdlRen);
  Check(renderer.CompositeSceneOffscreen(sdlRen), "CompositeSceneOffscreen succeeds with fused disableBloom ablation");
#ifdef OCTARINE_PROFILING
  CheckEq(renderer.GetFrameStats().rtSwitches, std::uint64_t{3},
          "Fused disableBloom skips bloom passes (3 RT switches: scene + world_post + access_post)");
  CheckEq(renderer.GetFrameStats().fullscreenPasses, std::uint64_t{2},
          "Fused disableBloom skips bloom passes (2 fullscreen passes: world_post + access_post)");
#endif
  RgbaPixel wp{};
  Check(ReadScenePixelAt(sdlRen, renderer.GetSceneTexture(), 64, 64, wp),
        "Readback succeeds after fused disableBloom ablation");
  Check(wp.r <= 10 && wp.g >= 230 && wp.b >= 250,
        "Fused disableBloom binds opaque black fallback (no bloom R boost, world_post B=255 active)");
  Renderer::SetPostProcessAblationsOverrideForTest(std::nullopt);

  // 2. Config-disabled bloom (SetBloomEnabled(false)) also safely binds 1x1 black fallback.
  matReg.SetBloomEnabled(false);
  renderer.BeginScene(sdlRen);
  renderer.DrawQueue(splitRq, sdlRen);
  Check(renderer.CompositeSceneOffscreen(sdlRen), "CompositeSceneOffscreen succeeds when fused bloom enabled=false");
#ifdef OCTARINE_PROFILING
  CheckEq(renderer.GetFrameStats().rtSwitches, std::uint64_t{3},
          "Fused bloom enabled=false skips bloom passes (3 RT switches)");
  CheckEq(renderer.GetFrameStats().fullscreenPasses, std::uint64_t{2},
          "Fused bloom enabled=false skips bloom passes (2 fullscreen passes)");
#endif
  Check(ReadScenePixelAt(sdlRen, renderer.GetSceneTexture(), 64, 64, wp),
        "Readback succeeds after fused bloom enabled=false");
  Check(wp.r <= 10 && wp.g >= 230 && wp.b >= 250,
        "Fused bloom enabled=false binds opaque black fallback cleanly without shader errors");

  // 3. OCTARINE_DISABLE_WORLD_POST=1 skips both when compositeMat==0, and falls back to standalone when composite!=0.
  matReg.SetBloomEnabled(true);
  Renderer::PostProcessAblationFlags ablateWorld{};
  ablateWorld.disableWorldPost = true;
  Renderer::SetPostProcessAblationsOverrideForTest(ablateWorld);
  renderer.BeginScene(sdlRen);
  renderer.DrawQueue(splitRq, sdlRen);
  Check(renderer.CompositeSceneOffscreen(sdlRen),
        "CompositeSceneOffscreen succeeds when disableWorldPost skips fused bloom without standalone composite");
#ifdef OCTARINE_PROFILING
  CheckEq(renderer.GetFrameStats().rtSwitches, std::uint64_t{2},
          "disableWorldPost with fused-only bloom skips bloom + world_post (2 RT switches)");
  CheckEq(renderer.GetFrameStats().fullscreenPasses, std::uint64_t{1},
          "disableWorldPost with fused-only bloom runs only access_post (1 fullscreen pass)");
#endif
  Check(ReadScenePixelAt(sdlRen, renderer.GetSceneTexture(), 64, 64, wp),
        "Readback succeeds after disableWorldPost ablation");
  Check(wp.r <= 10 && wp.g >= 230 && wp.b <= 10, "disableWorldPost leaves world quad untouched green");

  MaterialRegistry::BloomConfig fallbackCfg{tintMat, tintMat, tintMat, compMat, 50U, 0.25F, true, true, 0U};
  matReg.SetBloomConfig(fallbackCfg);
  renderer.BeginScene(sdlRen);
  renderer.DrawQueue(splitRq, sdlRen);
  Check(renderer.CompositeSceneOffscreen(sdlRen),
        "CompositeSceneOffscreen succeeds when disableWorldPost falls back to standalone compositeMat");
#ifdef OCTARINE_PROFILING
  CheckEq(renderer.GetFrameStats().rtSwitches, std::uint64_t{6},
          "disableWorldPost with fallback compositeMat runs standalone bloom (6 RT switches)");
  CheckEq(renderer.GetFrameStats().fullscreenPasses, std::uint64_t{5},
          "disableWorldPost with fallback compositeMat runs standalone bloom (5 fullscreen passes)");
#endif
  Renderer::SetPostProcessAblationsOverrideForTest(std::nullopt);
  matReg.SetWorldPostProcess(fusedWorldMat, 50U);
}

void VerifyOffscreenGpuFusedAndQuarterResBloom(EngineRuntime& runtime, Renderer& renderer, MaterialRegistry& matReg,
                                               const MaterialRegistry::MaterialId tintMat,
                                               const MaterialRegistry::MaterialId compMat,
                                               const std::filesystem::path& tempDir
#ifdef OCTARINE_PROFILING
                                               ,
                                               const double unfusedCoveredPixels
#endif
) {
  auto* sdlRen = runtime.SdlRenderer();
  const auto fusedPath = tempDir / "fused_world_post.frag.msl";
  {
    std::ofstream out(fusedPath, std::ios::binary);
    out << "#include <metal_stdlib>\nusing namespace metal;\n"
        << "struct main0_out { float4 color [[color(0)]]; };\n"
        << "struct main0_in { float4 c [[user(locn0)]]; float2 uv [[user(locn1)]]; };\n"
        << "fragment main0_out main0(main0_in in [[stage_in]], texture2d<float> t0 [[texture(0)]], "
        << "sampler s0 [[sampler(0)]], texture2d<float> t1 [[texture(1)]], sampler s1 [[sampler(1)]]) {\n"
        << "  float4 scene = t0.sample(s0, in.uv); float4 bloom = t1.sample(s1, in.uv);\n"
        << "  float errRed = (bloom.a < 0.5) ? 1.0 : 0.0;\n"
        << "  float r = max(max(scene.r, bloom.g * 0.75), errRed);\n"
        << "  main0_out o = {}; o.color = float4(r, scene.g, 1.0, 1.0); return o;\n}\n";
  }
  ShaderLoadOptions fusedOpts;
  fusedOpts.path = fusedPath.string();
  fusedOpts.numSamplers = 2;
  fusedOpts.numUniformBuffers = 0;
  const auto fusedSh = matReg.LoadShader("fused_world_post", fusedOpts);
  const auto fusedWorldMat = matReg.CreateMaterial(fusedSh);
  Check(fusedSh != 0U && fusedWorldMat != 0U, "Loaded 2-sampler fused world-post MSL shader");

  // Configure 1/4-res fused bloom (compositeMat == 0, fuseWithWorldPost == true, slot == 0).
  const MaterialRegistry::BloomConfig fusedCfg{tintMat, tintMat, tintMat, 0U, 50U, 0.25F, true, true, 0U};
  matReg.SetBloomConfig(fusedCfg);
  matReg.SetWorldPostProcess(fusedWorldMat, 50U);
  Check(matReg.IsBloomFusedWithWorldPost(), "IsBloomFusedWithWorldPost true when fused + world_post active");
  Check(matReg.IsBloomConfigured(), "IsBloomConfigured true for fused bloom even with compositeMat == 0");

  const RenderQueue splitRq = BuildWorldHudSplitQueue(SDL_Color{0, 240, 0, 255}, SDL_Color{240, 220, 20, 255});
  renderer.BeginScene(sdlRen);
  renderer.DrawQueue(splitRq, sdlRen);
  Check(renderer.CompositeSceneOffscreen(sdlRen), "CompositeSceneOffscreen runs after 1/4-res fused bloom");

#ifdef OCTARINE_PROFILING
  const RenderFrameStats& fusedStats = renderer.GetFrameStats();
  CheckEq(fusedStats.rtSwitches, std::uint64_t{6},
          "Fused bloom + world_post + access_post uses 6 RT switches (1 fewer than unfused 7)");
  CheckEq(fusedStats.rtClears, std::uint64_t{6},
          "Fused bloom + world_post + access_post uses 6 RT clears (1 fewer than unfused 7)");
  CheckEq(fusedStats.fullscreenPasses, std::uint64_t{5},
          "Fused bloom + world_post + access_post uses 5 fullscreen passes (1 fewer than unfused 6)");
  Check(fusedStats.coveredPixels < unfusedCoveredPixels,
        "1/4-res fused bloom covers strictly fewer pixels than 1/2-res unfused bloom");
#endif

  constexpr std::uint64_t kGpuSceneBytes = 320ULL * 180ULL * 4ULL;
  constexpr std::uint64_t kQuarterBloomBytes = 80ULL * 45ULL * 4ULL;
  CheckEq(renderer.GetBloomWidth(), 80, "1/4-res bloom allocates width 80 for 320x180 scene");
  CheckEq(renderer.GetBloomHeight(), 45, "1/4-res bloom allocates height 45 for 320x180 scene");
  CheckEq(renderer.GetEstimatedRenderTargetBytes(), (kGpuSceneBytes * 2ULL) + (kQuarterBloomBytes * 2ULL),
          "1/4-res bloom reallocates targets cleanly and updates GetEstimatedRenderTargetBytes()");

  RgbaPixel wp{};
  RgbaPixel hp{};
  Check(ReadScenePixelAt(sdlRen, renderer.GetSceneTexture(), 64, 64, wp), "Readback fused world pixel succeeded");
  Check(ReadScenePixelAt(sdlRen, renderer.GetSceneTexture(), 184, 56, hp), "Readback fused HUD pixel succeeded");
  Check(wp.r >= 160 && wp.g >= 230 && wp.b >= 250,
        "Fused world pass composited bloom texture (R boost) and world tint (B=255) in one pass");
  Check(hp.r >= 230 && hp.g >= 210 && hp.b <= 30, "HUD quad stayed isolated above fused world post layer");

  VerifyFusedBloomAblationsAndFallback(runtime, renderer, matReg, tintMat, compMat, fusedWorldMat, splitRq);

  // Runtime scale change to 0.125 and 1x1 minimum clamp on tiny scene target.
  matReg.SetBloomConfig(MaterialRegistry::BloomConfig{tintMat, tintMat, tintMat, 0U, 50U, 0.125F, true, true, 0U});
  renderer.BeginScene(sdlRen);
  renderer.DrawQueue(splitRq, sdlRen);
  CheckEq(renderer.GetBloomWidth(), 40, "Runtime scale 0.125 reallocates bloom width to 40");
  CheckEq(renderer.GetBloomHeight(), 23, "Runtime scale 0.125 reallocates bloom height to 23");
  constexpr std::uint64_t kEighthBloomBytes = 40ULL * 23ULL * 4ULL;
  CheckEq(renderer.GetEstimatedRenderTargetBytes(), (kGpuSceneBytes * 2ULL) + (kEighthBloomBytes * 2ULL),
          "Runtime scale 0.125 updates GetEstimatedRenderTargetBytes() accurately");

  Check(renderer.EnsureSceneTargetSize(sdlRen, 2, 2), "Resize scene target to 2x2 for 1x1 bloom clamp check");
  renderer.BeginScene(sdlRen);
  renderer.DrawQueue(splitRq, sdlRen);
  CheckEq(renderer.GetBloomWidth(), 1, "Tiny 2x2 scene at scale 0.125 clamps bloom width >= 1");
  CheckEq(renderer.GetBloomHeight(), 1, "Tiny 2x2 scene at scale 0.125 clamps bloom height >= 1");
  constexpr std::uint64_t kTinySceneBytes = 2ULL * 2ULL * 4ULL;
  constexpr std::uint64_t kTinyBloomBytes = 1ULL * 1ULL * 4ULL;
  CheckEq(renderer.GetEstimatedRenderTargetBytes(), (kTinySceneBytes * 2ULL) + (kTinyBloomBytes * 2ULL),
          "Tiny 2x2 scene with 1x1 bloom targets updates GetEstimatedRenderTargetBytes() accurately");
  Check(renderer.EnsureSceneTargetSize(sdlRen, 320, 180), "Restore scene target to 320x180");

  // Backward compatibility: switching back to standalone unfused bloom_composite works unchanged.
  matReg.SetBloomConfig(MaterialRegistry::BloomConfig{tintMat, tintMat, tintMat, compMat, 50U, 0.5F, true});
  matReg.SetWorldPostProcess(tintMat, 50U);
  Check(!matReg.IsBloomFusedWithWorldPost(), "Switching back to standalone disables IsBloomFusedWithWorldPost");
  renderer.BeginScene(sdlRen);
  renderer.DrawQueue(splitRq, sdlRen);
  Check(renderer.CompositeSceneOffscreen(sdlRen), "Standalone unfused bloom still works after fused mode");
#ifdef OCTARINE_PROFILING
  CheckEq(renderer.GetFrameStats().rtSwitches, std::uint64_t{7},
          "Restored standalone bloom + world_post uses 7 RT switches");
  CheckEq(renderer.GetFrameStats().fullscreenPasses, std::uint64_t{6},
          "Restored standalone bloom + world_post uses 6 fullscreen passes");
#endif
  CheckEq(renderer.GetBloomWidth(), 160, "Restored 0.5-scale standalone bloom width == 160");
  CheckEq(renderer.GetBloomHeight(), 90, "Restored 0.5-scale standalone bloom height == 90");
}

void VerifyOffscreenGpuBloomAndPost(EngineRuntime& runtime, Renderer& renderer, MaterialRegistry& matReg,
                                    const MaterialRegistry::MaterialId tintMat, const std::filesystem::path& tempDir) {
  const auto compPath = tempDir / "bloom_comp.frag.msl";
  {
    std::ofstream out(compPath, std::ios::binary);
    out << "#include <metal_stdlib>\nusing namespace metal;\n"
        << "struct main0_out { float4 color [[color(0)]]; };\n"
        << "struct main0_in { float4 c [[user(locn0)]]; float2 uv [[user(locn1)]]; };\n"
        << "fragment main0_out main0(main0_in in [[stage_in]], texture2d<float> t0 [[texture(0)]], "
        << "sampler s0 [[sampler(0)]], texture2d<float> t1 [[texture(1)]], sampler s1 [[sampler(1)]]) {\n"
        << "  float4 a = t0.sample(s0, in.uv); float4 b = t1.sample(s1, in.uv);\n"
        << "  main0_out o = {}; o.color = float4(max(a.r, b.r * 0.5), max(a.g, b.g * 0.5), a.b, 1.0); return o;\n}\n";
  }
  ShaderLoadOptions compOpts;
  compOpts.path = compPath.string();
  compOpts.numSamplers = 2;
  compOpts.numUniformBuffers = 0;
  const auto compSh = matReg.LoadShader("bloom_comp", compOpts);
  const auto compMat = matReg.CreateMaterial(compSh);
  Check(compSh != 0U && compMat != 0U, "Loaded 2-sampler bloom composite MSL shader");

  constexpr std::uint64_t kGpuSceneBytes = 320ULL * 180ULL * 4ULL;
  CheckEq(renderer.GetEstimatedRenderTargetBytes(), kGpuSceneBytes * 2ULL,
          "Offscreen GPU Renderer reports scene + post_scene RT bytes (no software backbuffer)");

  matReg.SetBloomConfig(MaterialRegistry::BloomConfig{tintMat, tintMat, tintMat, compMat, 50U, 0.5F, true});
  matReg.SetWorldPostProcess(tintMat, 50U);
  const RenderQueue splitRq = BuildWorldHudSplitQueue(SDL_Color{240, 80, 40, 255}, SDL_Color{40, 220, 120, 255});

  renderer.BeginScene(runtime.SdlRenderer());
  renderer.DrawQueue(splitRq, runtime.SdlRenderer());
  Check(renderer.CompositeSceneOffscreen(runtime.SdlRenderer()),
        "CompositeSceneOffscreen runs after bloom + world post ping-pong");
#ifdef OCTARINE_PROFILING
  const RenderFrameStats& splitStats = renderer.GetFrameStats();
  const double unfusedCoveredPixels = splitStats.coveredPixels;
  CheckEq(splitStats.rtSwitches, std::uint64_t{7},
          "Ping-pong bloom + world_post + access_post uses 7 RT switches (down from 11)");
  CheckEq(splitStats.fullscreenPasses, std::uint64_t{6},
          "Ping-pong bloom + world_post + access_post uses 6 fullscreen passes (down from 8)");
#endif
  constexpr std::uint64_t kGpuBloomBytes = 160ULL * 90ULL * 4ULL;
  CheckEq(renderer.GetEstimatedRenderTargetBytes(), (kGpuSceneBytes * 2ULL) + (kGpuBloomBytes * 2ULL),
          "Offscreen GPU Renderer includes bloom_tex_a_ + bloom_tex_b_ in RT bytes");

  VerifyOffscreenGpuFusedAndQuarterResBloom(runtime, renderer, matReg, tintMat, compMat, tempDir
#ifdef OCTARINE_PROFILING
                                            ,
                                            unfusedCoveredPixels
#endif
  );

  matReg.SetBloomEnabled(false);
  matReg.SetWorldPostProcess(0U, 50U);
}

void TestLiveOffscreenGpuRenderer() {
  EngineRuntime runtime;
  if (!runtime.InitSubsystems(/*headless=*/false, /*gpuOffscreen=*/true)) {
    std::cout << "[Offscreen GPU live test: SKIPPED (SDL InitSubsystems unavailable)]\n";
    return;
  }
  if (!runtime.CreateOffscreenGpuRenderer(320, 180)) {
    std::cout << "[Offscreen GPU live test: SKIPPED (hardware SDL_GPUDevice unavailable in this environment)]\n";
    runtime.Shutdown();
    return;
  }
  std::cout << "[Offscreen GPU live test: windowless hardware SDL_CreateGPURenderer(device, nullptr)]\n";

  Check(runtime.Window() == nullptr, "Offscreen GPU renderer creates no OS window");
  Check(runtime.SdlRenderer() != nullptr, "Offscreen GPU SDL_Renderer is non-null");
  Check(runtime.GpuDevice() != nullptr, "Offscreen GPU SDL_GPUDevice is non-null");
  Check(runtime.IsGpuRenderer(), "Offscreen GPU reports IsGpuRenderer() == true");
  Check(runtime.IsGpuOffscreen(), "Offscreen GPU reports IsGpuOffscreen() == true");
  CheckEq(runtime.OffscreenWidth(), 320, "OffscreenWidth() == 320");
  CheckEq(runtime.OffscreenHeight(), 180, "OffscreenHeight() == 180");

  Renderer renderer;
  Check(renderer.CreateScene(runtime.SdlRenderer(), 320, 180), "CreateScene succeeds on windowless GPU renderer");

  RenderQueue rq(16);
  auto& sq = rq.EmplaceSquare(0, 0.0F);
  sq.destRect = {32.0F, 32.0F, 64.0F, 64.0F};
  sq.color = {240, 80, 40, 255};
  rq.Sort();

  renderer.BeginScene(runtime.SdlRenderer());
  renderer.DrawQueue(rq, runtime.SdlRenderer());
  Check(!renderer.CompositeSceneOffscreen(runtime.SdlRenderer()),
        "CompositeSceneOffscreen returns false when no post-process material is set");
  renderer.Present(runtime.SdlRenderer());
  Check(SDL_FlushRenderer(runtime.SdlRenderer()), "SDL_FlushRenderer succeeds on offscreen GPU renderer");
  Check(SDL_WaitForGPUIdle(runtime.GpuDevice()), "SDL_WaitForGPUIdle succeeds on offscreen GPU device");

  // Verify pixels rendered into scene_texture_ on the hardware GPU.
  SDL_SetRenderTarget(runtime.SdlRenderer(), renderer.GetSceneTexture());
  SDL_Surface* readback = SDL_RenderReadPixels(runtime.SdlRenderer(), nullptr);
  Check(readback != nullptr, "SDL_RenderReadPixels from offscreen GPU scene_texture_ succeeds");
  if (readback != nullptr) {
    Uint8 r = 0;
    Uint8 g = 0;
    Uint8 b = 0;
    Uint8 a = 0;
    Check(SDL_ReadSurfacePixel(readback, 64, 64, &r, &g, &b, &a), "Pixel readback inside drawn quad succeeded");
    Check(r >= 230 && g >= 70 && g <= 90 && b >= 30 && b <= 50 && a >= 250,
          "Offscreen GPU rendered expected quad color (240, 80, 40, 255)");
    SDL_DestroySurface(readback);
  }

  // Verify offscreen post-process composite + OCTARINE_DISABLE_ACCESS_POST ablation + MaterialRegistry GPU stats.
  if ((SDL_GetGPUShaderFormats(runtime.GpuDevice()) & SDL_GPU_SHADERFORMAT_MSL) != 0U) {
    const auto tempDir = std::filesystem::temp_directory_path() / "octarine_gpu_perf_tooling_test";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);
    const auto mslPath = tempDir / "tint_post.frag.msl";
    {
      std::ofstream out(mslPath, std::ios::binary);
      out << "#include <metal_stdlib>\nusing namespace metal;\n"
          << "struct Ubo { float4 tint; };\n"
          << "struct main0_out { float4 color [[color(0)]]; };\n"
          << "struct main0_in { float4 c [[user(locn0)]]; float2 uv [[user(locn1)]]; };\n"
          << "fragment main0_out main0(main0_in in [[stage_in]], constant Ubo& u [[buffer(0)]], "
          << "texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
          << "  main0_out o = {}; o.color = t.sample(s, in.uv) * u.tint; return o;\n}\n";
    }
    MaterialRegistry matReg(runtime.SdlRenderer(), nullptr);
    ShaderLoadOptions opts;
    opts.path = mslPath.string();
    opts.numSamplers = 1;
    opts.numUniformBuffers = 1;
    const auto sh = matReg.LoadShader("tint_post", opts);
    const auto mat = matReg.CreateMaterial(sh);
    Check(sh != 0 && mat != 0, "Loaded MSL post shader on offscreen GPU device");
    Check(matReg.SetUniformVec4(mat, 0, 1.0F, 1.0F, 1.0F, 1.0F), "Set post shader uniform block");
    matReg.SetPostProcessMaterial(mat);
    renderer.SetMaterialRegistry(&matReg);
#ifdef OCTARINE_PROFILING
    matReg.ResetFrameStats();
#endif
    Check(renderer.CompositeSceneOffscreen(runtime.SdlRenderer()),
          "CompositeSceneOffscreen executes active post-process material");
#ifdef OCTARINE_PROFILING
    const auto& matStats = matReg.GetFrameStats();
    CheckEq(matStats.gpuStateRebuilds, std::uint64_t{1}, "MaterialRegistry records 1 gpuStateRebuilds");
    CheckEq(matStats.gpuStateBinds, std::uint64_t{2}, "MaterialRegistry records bind + reset gpuStateBinds");
    CheckEq(matStats.uboUploads, std::uint64_t{1}, "MaterialRegistry records 1 uboUploads");
    CheckEq(matStats.uboUploadBytes, std::uint64_t{16}, "MaterialRegistry records 16 uboUploadBytes");
#endif
    VerifyOffscreenGpuBloomAndPost(runtime, renderer, matReg, mat, tempDir);

    Renderer::PostProcessAblationFlags ablateAccess{};
    ablateAccess.disableAccessPost = true;
    Renderer::SetPostProcessAblationsOverrideForTest(ablateAccess);
    Check(!renderer.CompositeSceneOffscreen(runtime.SdlRenderer()),
          "CompositeSceneOffscreen skips pass when disableAccessPost ablation is enabled");
    Renderer::SetPostProcessAblationsOverrideForTest(std::nullopt);
    renderer.SetMaterialRegistry(nullptr);
    matReg.Shutdown();
    std::filesystem::remove_all(tempDir, ec);
  }

  renderer.DestroyScene();
  runtime.Shutdown();
  Check(!runtime.IsGpuOffscreen() && runtime.GpuDevice() == nullptr && runtime.SdlRenderer() == nullptr,
        "EngineRuntime::Shutdown cleanly releases windowless GPU renderer and device");
}
#endif

void TestRendererPingPongAndRtSwitches() {
  std::cout << "[Renderer Ping-Pong: ApplyFullscreenPass swaps active target with 1 RT switch]\n";
  SDL_Surface* surf = SDL_CreateSurface(64, 64, SDL_PIXELFORMAT_RGBA32);
  SDL_Renderer* swRen = (surf != nullptr) ? SDL_CreateSoftwareRenderer(surf) : nullptr;
  Check(swRen != nullptr, "Created software SDL_Renderer for ping-pong test");
  if (swRen == nullptr) {
    if (surf != nullptr) SDL_DestroySurface(surf);
    return;
  }

  MaterialRegistry matReg(swRen, nullptr);
  const auto sh = matReg.LoadShader("ping_pong_stub", "shaders/ping_pong_stub");
  const auto mat = matReg.CreateMaterial(sh);
  Check(mat != 0U, "Created stub material for ping-pong test");

  Renderer renderer;
  renderer.SetMaterialRegistry(&matReg);
  Check(renderer.CreateScene(swRen, 64, 64), "CreateScene(64, 64) succeeded");
  SDL_Texture* tex0 = renderer.GetSceneTexture();
  Check(tex0 != nullptr, "Initial scene_texture_ is non-null");

  RenderQueue rq(16);
  auto& sq = rq.EmplaceSquare(0, 0.0F);
  sq.destRect = {8.0F, 8.0F, 32.0F, 32.0F};
  sq.color = {240, 80, 40, 255};
  sq.blendMode = SDL_BLENDMODE_NONE;
  rq.Sort();

  renderer.BeginScene(swRen);
  renderer.DrawQueue(rq, swRen);

  Check(renderer.ApplyFullscreenPass(swRen, mat), "First ApplyFullscreenPass succeeded");
  SDL_Texture* tex1 = renderer.GetSceneTexture();
  Check(tex1 != nullptr && tex1 != tex0, "First ApplyFullscreenPass ping-pongs active scene_texture_");
  Check(SDL_GetRenderTarget(swRen) == tex1, "Active SDL render target stays bound to swapped scene_texture_");

#ifdef OCTARINE_PROFILING
  const RenderFrameStats afterFirst = renderer.GetFrameStats();
  CheckEq(afterFirst.rtSwitches, std::uint64_t{2},
          "BeginScene (1) + 1 ping-pong ApplyFullscreenPass (1) == 2 RT switches");
  CheckEq(afterFirst.fullscreenPasses, std::uint64_t{1},
          "Ping-pong ApplyFullscreenPass records 1 fullscreen pass (no copyback)");
  CheckEq(afterFirst.sdlDrawTexture, std::uint64_t{1},
          "Ping-pong ApplyFullscreenPass records 1 SDL_RenderTexture draw");
#endif

  Check(renderer.ApplyFullscreenPass(swRen, mat), "Second ApplyFullscreenPass succeeded");
  SDL_Texture* tex2 = renderer.GetSceneTexture();
  Check(tex2 == tex0, "Second ApplyFullscreenPass ping-pongs cleanly back to original texture");
  Check(SDL_GetRenderTarget(swRen) == tex2, "Active SDL render target matches second swapped scene_texture_");

  // Verify rendered quad survived both ping-pong passes cleanly.
  SDL_Surface* readback = SDL_RenderReadPixels(swRen, nullptr);
  Check(readback != nullptr, "Readback from swapped active scene_texture_ succeeded");
  if (readback != nullptr) {
    Uint8 r = 0;
    Uint8 g = 0;
    Uint8 b = 0;
    Uint8 a = 0;
    Check(SDL_ReadSurfacePixel(readback, 20, 20, &r, &g, &b, &a), "Pixel readback inside quad succeeded");
    Check(r >= 230 && g >= 70 && g <= 90 && b >= 30 && b <= 50 && a >= 250,
          "Quad color (240, 80, 40, 255) preserved across 2 ping-pong passes");
    SDL_DestroySurface(readback);
  }

  renderer.EndScene(swRen, false);
  renderer.DestroyScene();
  matReg.Shutdown();
  SDL_DestroyRenderer(swRen);
  SDL_DestroySurface(surf);
}

void TestHiDpiExpandClampedTargetSizing() {
  std::cout << "[HiDPI Expand: logical k rounding and clamped scene RT target sizing]\n";
  struct ExpandCase {
    const char* name;
    int winW;
    int winH;
    int expLogicalW;
    int expLogicalH;
    int expCompW;
    int expCompH;
    int expRtW;
    int expRtH;
  };
  const std::vector<ExpandCase> cases = {
      {"1280x720 base", 1280, 720, 1280, 720, 1280, 720, 1280, 720},
      {"1280x800 Steam Deck", 1280, 800, 1280, 800, 1280, 800, 1280, 800},
      {"1920x1080 FHD", 1920, 1080, 1920, 1080, 1920, 1080, 1920, 1080},
      {"2256x1504 Retina 3:2", 2256, 1504, 1128, 752, 2256, 1504, 1128, 752},
      {"2560x1440 QHD", 2560, 1440, 1280, 720, 2560, 1440, 1280, 720},
      {"3840x2160 4K", 3840, 2160, 1280, 720, 3840, 2160, 1280, 720},
  };
  for (const auto& c : cases) {
    const auto [logW, logH] = Renderer::ComputeLogicalSceneSize(1280, 720, c.winW, c.winH, PresentationMode::Expand);
    CheckEq(logW, c.expLogicalW, std::string(c.name) + ": logical width");
    CheckEq(logH, c.expLogicalH, std::string(c.name) + ": logical height");

    const SDL_FRect comp = Renderer::ComputeCompositeRect(logW, logH, c.winW, c.winH, PresentationMode::Expand);
    CheckEq(static_cast<int>(std::lround(comp.w)), c.expCompW, std::string(c.name) + ": composite width");
    CheckEq(static_cast<int>(std::lround(comp.h)), c.expCompH, std::string(c.name) + ": composite height");

    const auto [rtW, rtH] = Renderer::ComputeSceneTargetSize(logW, logH, comp, PresentationMode::Expand);
    CheckEq(rtW, c.expRtW, std::string(c.name) + ": clamped scene RT width");
    CheckEq(rtH, c.expRtH, std::string(c.name) + ": clamped scene RT height");
  }

  // Non-Expand Letterbox keeps physical composite dimensions for HiDPI crisp scaling.
  const SDL_FRect lbComp = Renderer::ComputeCompositeRect(1280, 720, 2560, 1440, PresentationMode::Letterbox);
  const auto [lbRtW, lbRtH] = Renderer::ComputeSceneTargetSize(1280, 720, lbComp, PresentationMode::Letterbox);
  CheckEq(lbRtW, 2560, "Letterbox scene RT keeps physical composite width");
  CheckEq(lbRtH, 1440, "Letterbox scene RT keeps physical composite height");
}

void TestRendererMemoryReportProvider() {
  std::cout << "[MemoryReport: Renderer GetEstimatedRenderTargetBytes and multi-instance provider lifecycle]\n";
  octarine::MemoryReport::ClearProviders();

  auto findRendererEntry = [](const octarine::MemoryReportSnapshot& snap) -> const octarine::MemoryReportEntry* {
    for (const auto& entry : snap.customEntries) {
      if (entry.name == "renderer_render_targets") {
        return &entry;
      }
    }
    return nullptr;
  };

  {
    const auto emptySnap = octarine::MemoryReport::Capture(nullptr);
    Check(findRendererEntry(emptySnap) == nullptr,
          "No renderer_render_targets entry registered when zero Renderer instances exist");
  }

  SDL_Surface* surf1 = SDL_CreateSurface(128, 64, SDL_PIXELFORMAT_RGBA32);
  SDL_Renderer* swRen1 = (surf1 != nullptr) ? SDL_CreateSoftwareRenderer(surf1) : nullptr;
  SDL_Surface* surf2 = SDL_CreateSurface(64, 32, SDL_PIXELFORMAT_RGBA32);
  SDL_Renderer* swRen2 = (surf2 != nullptr) ? SDL_CreateSoftwareRenderer(surf2) : nullptr;
  Check(swRen1 != nullptr && swRen2 != nullptr, "Created software renderers for MemoryReport test");
  if (swRen1 == nullptr || swRen2 == nullptr) {
    if (swRen1 != nullptr) SDL_DestroyRenderer(swRen1);
    if (swRen2 != nullptr) SDL_DestroyRenderer(swRen2);
    if (surf1 != nullptr) SDL_DestroySurface(surf1);
    if (surf2 != nullptr) SDL_DestroySurface(surf2);
    return;
  }

  MaterialRegistry matReg(swRen1, nullptr);
  const auto sh = matReg.LoadShader("mem_stub", "shaders/mem_stub");
  const auto mat = matReg.CreateMaterial(sh);

  auto r1 = std::make_unique<Renderer>();
  CheckEq(r1->GetEstimatedRenderTargetBytes(), std::uint64_t{0}, "Renderer reports 0 RT bytes before CreateScene");
  r1->SetMaterialRegistry(&matReg);
  Check(r1->CreateScene(swRen1, 128, 64), "r1 CreateScene(128, 64) succeeded");
  constexpr std::uint64_t kSurf1Bytes = 128ULL * 64ULL * 4ULL;
  CheckEq(r1->GetEstimatedRenderTargetBytes(), kSurf1Bytes * 2ULL,
          "Software Renderer reports scene_texture_ + software backbuffer bytes");

  Check(r1->ApplyFullscreenPass(swRen1, mat), "r1 ApplyFullscreenPass allocates post_scene_texture_");
  CheckEq(r1->GetEstimatedRenderTargetBytes(), kSurf1Bytes * 3ULL,
          "Renderer adds post_scene_texture_ bytes once allocated");

  {
    const auto snap1 = octarine::MemoryReport::Capture(nullptr);
    const auto* entry = findRendererEntry(snap1);
    Check(entry != nullptr, "MemoryReport includes renderer_render_targets entry");
    if (entry != nullptr) {
      CheckEq(entry->category, std::string("engine_renderer"), "Entry category is engine_renderer");
      CheckEq(entry->bytes, kSurf1Bytes * 3ULL, "MemoryReport bytes match r1 GetEstimatedRenderTargetBytes()");
      Check(snap1.accountedBytes >= entry->bytes, "MemoryReport accountedBytes includes renderer_render_targets");
    }
  }

  // Second instance: verify aggregation and out-of-order destruction (destroy r1 before r2).
  auto r2 = std::make_unique<Renderer>();
  Check(r2->CreateScene(swRen2, 64, 32), "r2 CreateScene(64, 32) succeeded");
  constexpr std::uint64_t kSurf2Bytes = 64ULL * 32ULL * 4ULL;
  CheckEq(r2->GetEstimatedRenderTargetBytes(), kSurf2Bytes * 2ULL,
          "r2 reports 64x32 scene_texture_ + software backbuffer bytes");

  {
    const auto snapBoth = octarine::MemoryReport::Capture(nullptr);
    const auto* entry = findRendererEntry(snapBoth);
    Check(entry != nullptr, "MemoryReport includes aggregated renderer_render_targets for 2 instances");
    if (entry != nullptr) {
      CheckEq(entry->bytes, (kSurf1Bytes * 3ULL) + (kSurf2Bytes * 2ULL),
              "MemoryReport sums bytes across both live Renderer instances");
    }
  }

  r1->DestroyScene();
  CheckEq(r1->GetEstimatedRenderTargetBytes(), std::uint64_t{0}, "DestroyScene resets r1 RT bytes to 0");
  r1.reset();  // Destroy first-created renderer while r2 is still live!

  {
    const auto snapOnlyR2 = octarine::MemoryReport::Capture(nullptr);
    const auto* entry = findRendererEntry(snapOnlyR2);
    Check(entry != nullptr, "Provider remains active for surviving r2 after r1 destruction");
    if (entry != nullptr) {
      CheckEq(entry->bytes, kSurf2Bytes * 2ULL, "MemoryReport safely reports only r2 bytes after r1 destroyed");
    }
  }

  r2->DestroyScene();
  r2.reset();

  {
    const auto snapAfterAll = octarine::MemoryReport::Capture(nullptr);
    Check(findRendererEntry(snapAfterAll) == nullptr,
          "Provider unregisters cleanly once last Renderer instance is destroyed");
  }

  matReg.Shutdown();
  SDL_DestroyRenderer(swRen1);
  SDL_DestroyRenderer(swRen2);
  SDL_DestroySurface(surf1);
  SDL_DestroySurface(surf2);
}

#if defined(__APPLE__) && TARGET_OS_OSX
struct FakeMacWindowState {
  id contentView = nullptr;
};

struct FakeMacViewState {
  id layer = nullptr;
  id subviews = nullptr;
};

struct FakeMacLayerState {
  int callCount = 0;
  bool lastValue = true;
  bool supportsCompositing = true;
};

struct FakeMacObjcRegistry {
  std::unordered_map<const void*, FakeMacWindowState*> windows;
  std::unordered_map<const void*, FakeMacViewState*> views;
  std::unordered_map<const void*, const std::vector<id>*> arrays;
  std::unordered_map<const void*, FakeMacLayerState*> layers;
};

FakeMacObjcRegistry& GetFakeMacObjcRegistry() {
  static FakeMacObjcRegistry registry{};
  return registry;
}

id ObjcAllocInit(Class cls) {
  using MsgSendClass = id (*)(Class, SEL);
  using MsgSendId = id (*)(id, SEL);
  id allocated = reinterpret_cast<MsgSendClass>(objc_msgSend)(cls, sel_registerName("alloc"));
  if (allocated == nullptr) {
    return nullptr;
  }
  return reinterpret_cast<MsgSendId>(objc_msgSend)(allocated, sel_registerName("init"));
}

struct ScopedObjcObject {
  id obj = nullptr;
  explicit ScopedObjcObject(id ptr) : obj(ptr) {}
  ScopedObjcObject(const ScopedObjcObject&) = delete;
  ScopedObjcObject& operator=(const ScopedObjcObject&) = delete;
  ScopedObjcObject(ScopedObjcObject&&) = delete;
  ScopedObjcObject& operator=(ScopedObjcObject&&) = delete;
  ~ScopedObjcObject() {
    if (obj != nullptr) {
      using MsgSendVoid = void (*)(id, SEL);
      reinterpret_cast<MsgSendVoid>(objc_msgSend)(obj, sel_registerName("release"));
    }
  }
};

id FakeWindowContentView(id self, SEL /*cmd*/) {
  const auto& reg = GetFakeMacObjcRegistry().windows;
  const auto it = reg.find(self);
  return (it != reg.end() && it->second != nullptr) ? it->second->contentView : nullptr;
}

id FakeViewLayer(id self, SEL /*cmd*/) {
  const auto& reg = GetFakeMacObjcRegistry().views;
  const auto it = reg.find(self);
  return (it != reg.end() && it->second != nullptr) ? it->second->layer : nullptr;
}

id FakeViewSubviews(id self, SEL /*cmd*/) {
  const auto& reg = GetFakeMacObjcRegistry().views;
  const auto it = reg.find(self);
  return (it != reg.end() && it->second != nullptr) ? it->second->subviews : nullptr;
}

unsigned long FakeArrayCount(id self, SEL /*cmd*/) {
  const auto& reg = GetFakeMacObjcRegistry().arrays;
  const auto it = reg.find(self);
  return (it != reg.end() && it->second != nullptr) ? static_cast<unsigned long>(it->second->size()) : 0UL;
}

id FakeArrayObjectAtIndex(id self, SEL /*cmd*/, const unsigned long index) {
  const auto& reg = GetFakeMacObjcRegistry().arrays;
  const auto it = reg.find(self);
  if (it == reg.end() || it->second == nullptr || index >= it->second->size()) {
    return nullptr;
  }
  return (*it->second)[index];
}

BOOL FakeLayerRespondsToSelector(id self, SEL /*cmd*/, SEL selector) {
  const auto& reg = GetFakeMacObjcRegistry().layers;
  const auto it = reg.find(self);
  if (selector == sel_registerName("setAllowsDisplayCompositing:") && it != reg.end() && it->second != nullptr) {
    return it->second->supportsCompositing ? YES : NO;
  }
  return class_respondsToSelector(object_getClass(self), selector) ? YES : NO;
}

void FakeLayerSetAllowsDisplayCompositing(id self, SEL /*cmd*/, const BOOL enabled) {
  const auto& reg = GetFakeMacObjcRegistry().layers;
  const auto it = reg.find(self);
  if (it != reg.end() && it->second != nullptr) {
    ++it->second->callCount;
    it->second->lastValue = (enabled != NO);
  }
}

struct FakeMacObjcClasses {
  Class windowCls = nullptr;
  Class viewCls = nullptr;
  Class arrayCls = nullptr;
  Class layerCls = nullptr;
};

struct ObjcMethodSpec {
  const char* selector;
  IMP impl;
  const char* encoding;
};

Class EnsureFakeObjcSubclass(const char* name, Class superClass, const std::vector<ObjcMethodSpec>& methods) {
  if (Class existing = objc_getClass(name); existing != nullptr) {
    return existing;
  }
  if (superClass == nullptr) {
    return nullptr;
  }
  Class cls = objc_allocateClassPair(superClass, name, 0);
  if (cls == nullptr) {
    return nullptr;
  }
  for (const auto& method : methods) {
    class_addMethod(cls, sel_registerName(method.selector), method.impl, method.encoding);
  }
  objc_registerClassPair(cls);
  return cls;
}

const char* ResolveObjcMethodEncoding(Class cls, const char* selector, const char* fallback) {
  if (cls == nullptr) {
    return fallback;
  }
  Method method = class_getInstanceMethod(cls, sel_registerName(selector));
  return method != nullptr ? method_getTypeEncoding(method) : fallback;
}

FakeMacObjcClasses EnsureFakeMacObjcClasses() {
  static const FakeMacObjcClasses classes = []() {
    Class nsObject = objc_getClass("NSObject");
    Class metalLayer = objc_getClass("CAMetalLayer");
    const char* respondsEnc = ResolveObjcMethodEncoding(nsObject, "respondsToSelector:", "c@::");
    const char* compositingEnc = ResolveObjcMethodEncoding(metalLayer, "setAllowsDisplayCompositing:", "v@:c");

    FakeMacObjcClasses out{};
    out.windowCls = EnsureFakeObjcSubclass("OctarineTestMacWindow", nsObject,
                                           {{"contentView", reinterpret_cast<IMP>(FakeWindowContentView), "@@:"}});
    out.viewCls = EnsureFakeObjcSubclass("OctarineTestMacView", nsObject,
                                         {{"layer", reinterpret_cast<IMP>(FakeViewLayer), "@@:"},
                                          {"subviews", reinterpret_cast<IMP>(FakeViewSubviews), "@@:"}});
    out.arrayCls = EnsureFakeObjcSubclass("OctarineTestMacArray", nsObject,
                                          {{"count", reinterpret_cast<IMP>(FakeArrayCount), "Q@:"},
                                           {"objectAtIndex:", reinterpret_cast<IMP>(FakeArrayObjectAtIndex), "@@:Q"}});
    out.layerCls = EnsureFakeObjcSubclass(
        "OctarineTestMacMetalLayer", metalLayer,
        {{"respondsToSelector:", reinterpret_cast<IMP>(FakeLayerRespondsToSelector), respondsEnc},
         {"setAllowsDisplayCompositing:", reinterpret_cast<IMP>(FakeLayerSetAllowsDisplayCompositing),
          compositingEnc}});
    return out;
  }();
  return classes;
}

struct ScopedSdlVideoInit {
  bool ownsVideoInit = false;
  bool ready = false;

  ScopedSdlVideoInit() {
    if ((SDL_WasInit(SDL_INIT_VIDEO) & SDL_INIT_VIDEO) != 0U) {
      ready = true;
      return;
    }
    if (SDL_Init(SDL_INIT_VIDEO)) {
      ownsVideoInit = true;
      ready = true;
    }
  }
  ScopedSdlVideoInit(const ScopedSdlVideoInit&) = delete;
  ScopedSdlVideoInit& operator=(const ScopedSdlVideoInit&) = delete;
  ScopedSdlVideoInit(ScopedSdlVideoInit&&) = delete;
  ScopedSdlVideoInit& operator=(ScopedSdlVideoInit&&) = delete;
  ~ScopedSdlVideoInit() {
    if (ownsVideoInit) {
      SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
  }
};

struct ScopedTestAutoreleasePool {
  id pool = nullptr;
  ScopedTestAutoreleasePool() : pool(ObjcAllocInit(objc_getClass("NSAutoreleasePool"))) {}
  ScopedTestAutoreleasePool(const ScopedTestAutoreleasePool&) = delete;
  ScopedTestAutoreleasePool& operator=(const ScopedTestAutoreleasePool&) = delete;
  ScopedTestAutoreleasePool(ScopedTestAutoreleasePool&&) = delete;
  ScopedTestAutoreleasePool& operator=(ScopedTestAutoreleasePool&&) = delete;
  ~ScopedTestAutoreleasePool() {
    if (pool != nullptr) {
      using MsgSendVoid = void (*)(id, SEL);
      reinterpret_cast<MsgSendVoid>(objc_msgSend)(pool, sel_registerName("drain"));
    }
  }
};

struct ScopedCocoaWindowProperty {
  SDL_PropertiesID props = 0;
  void* originalWindow = nullptr;

  explicit ScopedCocoaWindowProperty(const SDL_PropertiesID windowProps)
      : props(windowProps),
        originalWindow(SDL_GetPointerProperty(windowProps, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr)) {}
  ScopedCocoaWindowProperty(const ScopedCocoaWindowProperty&) = delete;
  ScopedCocoaWindowProperty& operator=(const ScopedCocoaWindowProperty&) = delete;
  ScopedCocoaWindowProperty(ScopedCocoaWindowProperty&&) = delete;
  ScopedCocoaWindowProperty& operator=(ScopedCocoaWindowProperty&&) = delete;
  ~ScopedCocoaWindowProperty() {
    if (props != 0) {
      SDL_SetPointerProperty(props, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, originalWindow);
    }
  }
};

struct MacMetalVSyncTestFixture {
  // Member order guarantees reverse-order teardown: registryGuard -> ObjC objects -> stack state.
  FakeMacWindowState winState{};
  FakeMacViewState rootState{};
  FakeMacViewState leafState{};
  FakeMacViewState nonMetalState{};
  FakeMacViewState containerState{};
  FakeMacViewState metalViewState{};
  FakeMacViewState cycleAState{};
  FakeMacViewState cycleBState{};
  FakeMacLayerState metalLayerState{};
  std::vector<id> rootChildren{};
  std::vector<id> nestedChildren{};
  std::vector<id> cycleAChildren{};
  std::vector<id> cycleBChildren{};

  ScopedObjcObject fakeWindow;
  ScopedObjcObject rootView;
  ScopedObjcObject leafNoSubviews;
  ScopedObjcObject nonMetalView;
  ScopedObjcObject nonMetalLayer;
  ScopedObjcObject childContainer;
  ScopedObjcObject metalView;
  ScopedObjcObject cycleViewA;
  ScopedObjcObject cycleViewB;
  ScopedObjcObject metalLayer;
  ScopedObjcObject rootChildrenArr;
  ScopedObjcObject childChildrenArr;
  ScopedObjcObject cycleAChildrenArr;
  ScopedObjcObject cycleBChildrenArr;

  struct RegistryGuard {
    MacMetalVSyncTestFixture* owner = nullptr;
    ~RegistryGuard() {
      if (owner == nullptr) return;
      auto& reg = GetFakeMacObjcRegistry();
      reg.windows.erase(owner->fakeWindow.obj);
      reg.views.erase(owner->rootView.obj);
      reg.views.erase(owner->leafNoSubviews.obj);
      reg.views.erase(owner->nonMetalView.obj);
      reg.views.erase(owner->childContainer.obj);
      reg.views.erase(owner->metalView.obj);
      reg.views.erase(owner->cycleViewA.obj);
      reg.views.erase(owner->cycleViewB.obj);
      reg.arrays.erase(owner->rootChildrenArr.obj);
      reg.arrays.erase(owner->childChildrenArr.obj);
      reg.arrays.erase(owner->cycleAChildrenArr.obj);
      reg.arrays.erase(owner->cycleBChildrenArr.obj);
      reg.layers.erase(owner->metalLayer.obj);
    }
  } registryGuard{this};

  explicit MacMetalVSyncTestFixture(const FakeMacObjcClasses& classes)
      : fakeWindow(ObjcAllocInit(classes.windowCls)),
        rootView(ObjcAllocInit(classes.viewCls)),
        leafNoSubviews(ObjcAllocInit(classes.viewCls)),
        nonMetalView(ObjcAllocInit(classes.viewCls)),
        nonMetalLayer(ObjcAllocInit(objc_getClass("NSObject"))),
        childContainer(ObjcAllocInit(classes.viewCls)),
        metalView(ObjcAllocInit(classes.viewCls)),
        cycleViewA(ObjcAllocInit(classes.viewCls)),
        cycleViewB(ObjcAllocInit(classes.viewCls)),
        metalLayer(ObjcAllocInit(classes.layerCls)),
        rootChildrenArr(ObjcAllocInit(classes.arrayCls)),
        childChildrenArr(ObjcAllocInit(classes.arrayCls)),
        cycleAChildrenArr(ObjcAllocInit(classes.arrayCls)),
        cycleBChildrenArr(ObjcAllocInit(classes.arrayCls)) {}

  [[nodiscard]] bool WireRegistry() {
    const std::array<id, 14> objs = {
        fakeWindow.obj,      rootView.obj,         leafNoSubviews.obj,    nonMetalView.obj,     nonMetalLayer.obj,
        childContainer.obj,  metalView.obj,        cycleViewA.obj,        cycleViewB.obj,       metalLayer.obj,
        rootChildrenArr.obj, childChildrenArr.obj, cycleAChildrenArr.obj, cycleBChildrenArr.obj};
    for (id obj : objs) {
      if (obj == nullptr) {
        return false;
      }
    }
    rootChildren = {leafNoSubviews.obj, nullptr, nonMetalView.obj, childContainer.obj};
    nestedChildren = {metalView.obj};
    cycleAChildren = {cycleViewB.obj};
    cycleBChildren = {cycleViewA.obj};

    nonMetalState.layer = nonMetalLayer.obj;
    containerState.subviews = childChildrenArr.obj;
    rootState.subviews = rootChildrenArr.obj;
    cycleAState.subviews = cycleAChildrenArr.obj;
    cycleBState.subviews = cycleBChildrenArr.obj;

    auto& reg = GetFakeMacObjcRegistry();
    reg.windows[fakeWindow.obj] = &winState;
    reg.views[rootView.obj] = &rootState;
    reg.views[leafNoSubviews.obj] = &leafState;
    reg.views[nonMetalView.obj] = &nonMetalState;
    reg.views[childContainer.obj] = &containerState;
    reg.views[metalView.obj] = &metalViewState;
    reg.views[cycleViewA.obj] = &cycleAState;
    reg.views[cycleViewB.obj] = &cycleBState;
    reg.arrays[rootChildrenArr.obj] = &rootChildren;
    reg.arrays[childChildrenArr.obj] = &nestedChildren;
    reg.arrays[cycleAChildrenArr.obj] = &cycleAChildren;
    reg.arrays[cycleBChildrenArr.obj] = &cycleBChildren;
    reg.layers[metalLayer.obj] = &metalLayerState;
    return true;
  }
};

void TestMacMetalLayerVSyncLookup() {
  std::cout << "[macOS Metal VSync: nested CAMetalLayer view lookup and display compositing toggle]\n";
  Renderer::ApplyVSync(nullptr, false);

  const ScopedSdlVideoInit sdlVideo;
  if (!sdlVideo.ready) {
    std::cout << "[macOS Metal VSync: SKIPPED (SDL_INIT_VIDEO unavailable)]\n";
    return;
  }
  SDL_Window* win = SDL_CreateWindow("OctarineMacMetalVSyncTest", 64, 64, SDL_WINDOW_HIDDEN);
  SDL_Renderer* ren = (win != nullptr) ? SDL_CreateRenderer(win, "software") : nullptr;
  Check(win != nullptr && ren != nullptr, "Created dummy window + software renderer for macOS VSync lookup test");
  if (win == nullptr || ren == nullptr) {
    if (ren != nullptr) SDL_DestroyRenderer(ren);
    if (win != nullptr) SDL_DestroyWindow(win);
    return;
  }

  const auto classes = EnsureFakeMacObjcClasses();
  Check(classes.windowCls != nullptr && classes.viewCls != nullptr && classes.arrayCls != nullptr &&
            classes.layerCls != nullptr,
        "Registered fake Objective-C test classes and CAMetalLayer subclass");
  if (classes.windowCls != nullptr && classes.viewCls != nullptr && classes.arrayCls != nullptr &&
      classes.layerCls != nullptr) {
    const ScopedTestAutoreleasePool autoreleasePool;
    const SDL_PropertiesID props = SDL_GetWindowProperties(win);
    const ScopedCocoaWindowProperty savedWindowProp(props);

    // 1. No Cocoa window pointer set: safe no-op.
    SDL_SetPointerProperty(props, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
    Renderer::ApplyVSync(ren, false);

    MacMetalVSyncTestFixture fx(classes);
    const bool wired = fx.WireRegistry();
    Check(wired, "Allocated and registered fake Objective-C test hierarchy");
    if (wired) {
      SDL_SetPointerProperty(props, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, fx.fakeWindow.obj);

      // 2. Null contentView: safe no-op.
      fx.winState.contentView = nullptr;
      Renderer::ApplyVSync(ren, false);
      CheckEq(fx.metalLayerState.callCount, 0, "Null contentView does not invoke setAllowsDisplayCompositing:");

      // 3. View hierarchy without CAMetalLayer: walks subviews and leaves compositing untouched.
      fx.winState.contentView = fx.rootView.obj;
      fx.metalViewState.layer = nullptr;
      Renderer::ApplyVSync(ren, false);
      CheckEq(fx.metalLayerState.callCount, 0, "Hierarchy without CAMetalLayer leaves compositing untouched");

      // 4. Direct CAMetalLayer on root contentView.
      fx.rootState.layer = fx.metalLayer.obj;
      Renderer::ApplyVSync(ren, false);
      CheckEq(fx.metalLayerState.callCount, 1, "ApplyVSync(false) finds CAMetalLayer directly on root contentView");
      Check(!fx.metalLayerState.lastValue, "Direct root CAMetalLayer disables display compositing");
      fx.rootState.layer = nullptr;

      // 5. Nested CAMetalLayer on child subview: ApplyVSync(false/true) toggles display compositing.
      fx.metalViewState.layer = fx.metalLayer.obj;
      Renderer::ApplyVSync(ren, true);
      CheckEq(fx.metalLayerState.callCount, 2, "ApplyVSync(true) finds nested CAMetalLayer in child subview");
      Check(fx.metalLayerState.lastValue, "ApplyVSync(true) re-enables CAMetalLayer display compositing");

      Renderer::ApplyVSync(ren, false);
      CheckEq(fx.metalLayerState.callCount, 3, "ApplyVSync(false) toggles nested CAMetalLayer off");
      Check(!fx.metalLayerState.lastValue, "ApplyVSync(false) disables nested CAMetalLayer display compositing");

      // 6. Layer reporting respondsToSelector: == NO skips setAllowsDisplayCompositing:.
      fx.metalLayerState.supportsCompositing = false;
      Renderer::ApplyVSync(ren, true);
      CheckEq(fx.metalLayerState.callCount, 3, "respondsToSelector: == NO skips setAllowsDisplayCompositing:");

      // 7. Cyclic subview graph terminates cleanly via bounded visit cap.
      fx.winState.contentView = fx.cycleViewA.obj;
      Renderer::ApplyVSync(ren, false);
      CheckEq(fx.metalLayerState.callCount, 3, "Cyclic subview graph terminates cleanly without hanging");
    }
  }

  SDL_DestroyRenderer(ren);
  SDL_DestroyWindow(win);
}
#endif

}  // namespace

OCTARINE_TEST_SUITE(GpuPerfToolingTest) {
  TestGpuDebugModeDecisionLogic();
#ifndef OCTARINE_SHIPPED
  TestGpuOffscreenSizeParsing();
  TestPostProcessAblationParsing();
#endif
  TestRenderTimingSnapshotDefaultsAndUpdate();
  TestRenderFrameStatsAndRenderQueueStatsAggregation();
  TestRendererPingPongAndRtSwitches();
  TestHiDpiExpandClampedTargetSizing();
  TestRendererMemoryReportProvider();
#if defined(__APPLE__) && TARGET_OS_OSX
  TestMacMetalLayerVSyncLookup();
#endif
#ifndef OCTARINE_SHIPPED
  TestLiveOffscreenGpuRenderer();
#endif
  return octarine::test::ReportSummary("GpuPerfToolingTest");
}
