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
#include <optional>
#include <sol/sol.hpp>
#include <string>
#include <vector>

#include "Components/ViewportInfo.h"
#include "ECS/Registry.h"
#include "Engine/EngineContext.h"
#include "Engine/EngineRuntime.h"
#include "Engine/FrameLoop.h"
#include "EventBus/EventBus.h"
#include "Game/Game.h"
#include "Game/GameConfig.h"
#include "General/BlendMode.h"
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

}  // namespace

OCTARINE_TEST_SUITE(GpuPerfToolingTest) {
  TestGpuDebugModeDecisionLogic();
#ifndef OCTARINE_SHIPPED
  TestGpuOffscreenSizeParsing();
  TestPostProcessAblationParsing();
#endif
  TestRenderTimingSnapshotDefaultsAndUpdate();
  TestRenderFrameStatsAndRenderQueueStatsAggregation();
#ifndef OCTARINE_SHIPPED
  TestLiveOffscreenGpuRenderer();
#endif
  return octarine::test::ReportSummary("GpuPerfToolingTest");
}
