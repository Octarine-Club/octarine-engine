#include <benchmark/benchmark.h>

#include <cstdint>
#include <string>

#include "BenchCommon.h"
#include "Components/CameraComponents.h"
#include "ECS/Context.h"
#include "ECS/Registry.h"
#include "Game/EngineOptions.h"
#include "Game/GameConfig.h"
#include "General/ThreadPool.h"
#include "Renderer/RenderQueue.h"
#include "Renderer/RenderQueueStats.h"
#include "Systems/ParticleSimulationSystem.h"
#include "Systems/Particles/ParticleEffectDef.h"
#include "Systems/Particles/ParticleTypes.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/Particles/ParticleWorldRender.h"
#include "Systems/RenderParticleSystem.h"

namespace {

using octarine::BlendMode;
using octarine::particles::AttractorDesc;
using octarine::particles::BurstParams;
using octarine::particles::ColorKeyframe;
using octarine::particles::CurveInterp;
using octarine::particles::EffectId;
using octarine::particles::EmitShapeType;
using octarine::particles::EmitterLayerDef;
using octarine::particles::ParticleEffectDef;
using octarine::particles::ParticleEffectRegistry;
using octarine::particles::ParticleRenderOptions;
using octarine::particles::ParticleRenderStaging;
using octarine::particles::ParticleWorld;

constexpr float kFixedStepDt = 1.0F / 60.0F;
constexpr std::uint32_t kStaggerFrames = 90U;  // 1.5 s lifetime at 60 Hz for continuous steady-state compaction/respawn
constexpr std::uint32_t kBenchBlocks = 384U;   // 98,304 particle arena capacity (ample headroom for 50k + FIFO waves)
constexpr std::uint32_t kBenchHeightBlocks = 16U;
constexpr std::uint32_t kBench25DHeightBlocks = 128U;  // 32,768 2.5D height particles capacity

// Bounded viewport-safe effect:
// Spawns inside [160, 1120] x [120, 600] with speed <= 60 px/s, drag = 2.0/s, gravity = 0.
// Maximum travel over infinite time is v0 / drag = 30 px, guaranteeing 100% of particles
// remain strictly inside the 1280x720 viewport with non-zero size and alpha on every frame.
ParticleEffectDef MakeBoundedVisibleEffect() {
  ParticleEffectDef def = ParticleEffectDef::MakeDefault();
  def.layerCount = 1U;

  EmitterLayerDef& layer = def.layers[0];
  layer.shapeType = EmitShapeType::Box;
  layer.shapeWidth = 960.0F;
  layer.shapeHeight = 480.0F;
  layer.speed = {10.0F, 60.0F};
  layer.drag = 2.0F;
  layer.gravityX = 0.0F;
  layer.gravityY = 0.0F;
  layer.lifetime = {1.5F, 1.5F};
  layer.size = {4.0F, 6.0F};
  layer.layer = 50;
  layer.blendMode = BlendMode::Blend;

  ParticleEffectRegistry::BakeFloatLut({{0.0F, 1.0F}, {1.0F, 0.5F}}, CurveInterp::Linear, layer.sizeLut);
  ParticleEffectRegistry::BakeColorLut(
      {
          ColorKeyframe{0.0F, SDL_FColor{1.0F, 0.78F, 0.47F, 1.0F}},
          ColorKeyframe{1.0F, SDL_FColor{0.70F, 0.24F, 0.16F, 0.25F}},
      },
      CurveInterp::Linear, layer.colorLut);
  return def;
}

// 2.5D height + bounce + attractor-driven effect exercising LayerFeatureMask::kHeight25D and kAttractors.
ParticleEffectDef Make25DAttractorEffect() {
  ParticleEffectDef def = MakeBoundedVisibleEffect();
  EmitterLayerDef& layer = def.layers[0];
  layer.hasHeight = true;
  layer.drawShadow = true;
  layer.initialZ = {12.0F, 64.0F};
  layer.initialVz = {60.0F, 220.0F};
  layer.gravityZ = -500.0F;
  layer.restitution = 0.45F;
  layer.groundFriction = 0.85F;
  layer.attractorMask = 0x1U;
  return def;
}

struct ParticleBenchFixture {
  Registry registry{};
  ParticleSimulationSystem simSystem{};
  RenderParticleSystem renderSystem{};
  EffectId fxId{};
  BurstParams originBurst{};

  explicit ParticleBenchFixture(const std::uint32_t targetCount, const bool enable25DAttractors = false) {
    GameConfig gameCfg{};
    gameCfg.windowWidth = 1280;
    gameCfg.windowHeight = 720;
    registry.Set<GameConfig>(gameCfg);

    CameraComponent cam{};
    cam.viewport = {0.0F, 0.0F, 1280.0F, 720.0F};
    cam.zoom = 1.0F;
    registry.Set<CameraComponent>(cam);

    FrameTimingState timing{};
    timing.frameDt = kFixedStepDt;
    timing.simClockDt = kFixedStepDt;
    registry.Set<FrameTimingState>(timing);

    auto& queue = registry.Set<RenderQueue>(RenderQueue(256U));
    queue.SetLayerYSort(50U, false);

    const std::uint32_t heightBlocks = enable25DAttractors ? kBench25DHeightBlocks : kBenchHeightBlocks;
    auto& world = registry.Set<ParticleWorld>(ParticleWorld(kBenchBlocks, heightBlocks));
    world.SetSeed(12345U);
    if (enable25DAttractors) {
      fxId = world.Effects().UpsertEffect("bench_25d_attractors", Make25DAttractorEffect());
      AttractorDesc a0{};
      a0.x = 420.0F;
      a0.y = 260.0F;
      a0.strength = 180.0F;
      a0.radius = 420.0F;
      a0.tangentStrength = 90.0F;
      a0.channelMask = 0x1U;
      static_cast<void>(world.AddAttractor(a0));

      AttractorDesc a1{};
      a1.x = 860.0F;
      a1.y = 460.0F;
      a1.strength = 160.0F;
      a1.radius = 420.0F;
      a1.tangentStrength = -85.0F;
      a1.channelMask = 0x1U;
      static_cast<void>(world.AddAttractor(a1));

      AttractorDesc a2{};
      a2.x = 640.0F;
      a2.y = 360.0F;
      a2.strength = -120.0F;
      a2.radius = 240.0F;
      a2.tangentStrength = 40.0F;
      a2.channelMask = 0x1U;
      static_cast<void>(world.AddAttractor(a2));

      AttractorDesc a3{};
      a3.x = 640.0F;
      a3.y = 360.0F;
      a3.strength = 60.0F;
      a3.radius = 0.0F;
      a3.channelMask = 0x1U;
      static_cast<void>(world.AddAttractor(a3));
    } else {
      fxId = world.Effects().UpsertEffect("bench_visible", MakeBoundedVisibleEffect());
    }

    originBurst.x = 640.0F;
    originBurst.y = 360.0F;

    // Pre-fill in kStaggerFrames FIFO cohorts so every steady-state frame exercises real
    // expiration, swap-pop compaction, O(1) block free-list reuse, and continuous respawn.
    const ContextFacade ctx(&registry, kFixedStepDt, nullptr, nullptr);
    const std::uint32_t perFrame = targetCount / kStaggerFrames;
    const std::uint32_t remainder = targetCount % kStaggerFrames;
    for (std::uint32_t f = 0U; f < kStaggerFrames; ++f) {
      if (f > 0U) {
        simSystem(ctx);
      }
      BurstParams wave = originBurst;
      wave.explicitCount = perFrame + ((f < remainder) ? 1U : 0U);
      static_cast<void>(world.Burst(fxId, wave));
    }

    // Warmup pass initializes shared static quad indices, ThreadPool workers, and RenderQueue sort scratch.
    static_cast<void>(ParticleWorld::SharedQuadIndices());
    queue.Clear();
    simSystem(ctx);
    RefillToTarget(targetCount);
    renderSystem(ctx);
    queue.Sort();
  }

  void RefillToTarget(const std::uint32_t targetCount) {
    auto& world = registry.Get<ParticleWorld>();
    const std::uint32_t active = world.ActiveParticleCount();
    if (active < targetCount) {
      BurstParams refill = originBurst;
      refill.explicitCount = targetCount - active;
      static_cast<void>(world.Burst(fxId, refill));
    }
  }
};

void ReportParticleRenderCounters(benchmark::State& state, const RenderQueue& queue,
                                  const std::uint32_t expectedCount) {
  const RenderQueueStats stats = AnalyzeRenderQueue(queue);
  const std::uint64_t emittedQuads = stats.totalVertices / 4U;

  bench::ReportRenderQueue(state, queue);
  state.counters["render_keys"] = static_cast<double>(stats.commandCount);
  state.counters["emitted"] = static_cast<double>(emittedQuads);

  if (emittedQuads != static_cast<std::uint64_t>(expectedCount)) {
    state.SkipWithError("Expected emitted == " + std::to_string(expectedCount) + ", got " +
                        std::to_string(emittedQuads));
  }
}

void RunParticlesSimulateBench(benchmark::State& state, const std::uint32_t particleCount) {
  ThreadPool::SetForceSerial(false);
  ParticleBenchFixture fixture(particleCount);
  auto& world = fixture.registry.Get<ParticleWorld>();
  auto& queue = fixture.registry.Get<RenderQueue>();
  const ContextFacade ctx(&fixture.registry, kFixedStepDt, nullptr, nullptr);

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(static_cast<double>(particleCount));

  for (auto _ : state) {
    fixture.simSystem(ctx);
    fixture.RefillToTarget(particleCount);
    benchmark::DoNotOptimize(world.ActiveParticleCount());
  }

  allocScope.Stop();
  hwScope.Stop();

  // Verify outside the timed loop that all N simulated particles remain visibly inside 1280x720.
  queue.Clear();
  fixture.renderSystem(ctx);
  queue.Sort();

  bench::ReportPerEntity(state, static_cast<double>(particleCount));
  ReportParticleRenderCounters(state, queue, particleCount);
  allocScope.Report(state);
  hwScope.Report(state);
}

void RunParticlesSimulateAndRenderBench(benchmark::State& state, const std::uint32_t particleCount) {
  ThreadPool::SetForceSerial(false);
  ParticleBenchFixture fixture(particleCount);
  auto& queue = fixture.registry.Get<RenderQueue>();
  const ContextFacade ctx(&fixture.registry, kFixedStepDt, nullptr, nullptr);

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(static_cast<double>(particleCount));

  for (auto _ : state) {
    queue.Clear();
    fixture.simSystem(ctx);
    fixture.RefillToTarget(particleCount);
    fixture.renderSystem(ctx);
    queue.Sort();
    benchmark::DoNotOptimize(queue.Size());
  }

  allocScope.Stop();
  hwScope.Stop();

  bench::ReportPerEntity(state, static_cast<double>(particleCount));
  ReportParticleRenderCounters(state, queue, particleCount);
  allocScope.Report(state);
  hwScope.Report(state);
}

// Pure-CPU render staging benchmark isolated from simulation and RenderQueue submission.
void BM_Particles_StagingOnly(benchmark::State& state) {
  ThreadPool::SetForceSerial(false);
  const auto particleCount = static_cast<std::uint32_t>(state.range(0));
  ParticleBenchFixture fixture(particleCount);
  const auto& world = fixture.registry.Get<ParticleWorld>();

  ParticleRenderOptions opts{};
  opts.viewport.camRect = {0.0F, 0.0F, 1280.0F, 720.0F};
  opts.viewport.zoom = 1.0F;
  opts.viewport.winW = 1280.0F;
  opts.viewport.winH = 720.0F;
  opts.rendererIsGpu = true;

  ParticleRenderStaging staging{};
  staging.ResetCapacity(static_cast<std::size_t>(world.MaxVertexQuads()) * 4U);

  // Warm-up pass initializes staging scratch vectors before AllocScope starts.
  octarine::particles::BuildParticleRenderStaging(world, opts, staging);

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(static_cast<double>(particleCount));

  for (auto _ : state) {
    staging.ClearFrame();
    octarine::particles::BuildParticleRenderStaging(world, opts, staging);
    benchmark::DoNotOptimize(staging.vertexCount);
    benchmark::DoNotOptimize(staging.batches.size());
  }

  allocScope.Stop();
  hwScope.Stop();

  const std::uint64_t stagedQuads = staging.vertexCount / 4U;
  state.counters["staged_batches"] = static_cast<double>(staging.batches.size());
  state.counters["emitted"] = static_cast<double>(stagedQuads);
  if (stagedQuads != static_cast<std::uint64_t>(particleCount)) {
    state.SkipWithError("Expected staged quads == " + std::to_string(particleCount) + ", got " +
                        std::to_string(stagedQuads));
  }
  bench::ReportPerEntity(state, static_cast<double>(particleCount));
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_Particles_StagingOnly)->Name("Sys/Particles/StagingOnly")->Arg(20000)->Arg(50000);

// 2.5D height integration + ground bounce + 4-attractor radial/vortex simulation pass.
void BM_Particles_Simulate25DAttractors(benchmark::State& state) {
  ThreadPool::SetForceSerial(false);
  const auto particleCount = static_cast<std::uint32_t>(state.range(0));
  ParticleBenchFixture fixture(particleCount, /*enable25DAttractors=*/true);
  auto& world = fixture.registry.Get<ParticleWorld>();
  const ContextFacade ctx(&fixture.registry, kFixedStepDt, nullptr, nullptr);

  if (world.ActiveHeightBlockCount() == 0U) {
    state.SkipWithError("Expected 2.5D height blocks to be active");
    return;
  }

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(static_cast<double>(particleCount));

  for (auto _ : state) {
    fixture.simSystem(ctx);
    fixture.RefillToTarget(particleCount);
    benchmark::DoNotOptimize(world.ActiveParticleCount());
  }

  allocScope.Stop();
  hwScope.Stop();

  state.counters["height_blocks"] = static_cast<double>(world.ActiveHeightBlockCount());
  bench::ReportPerEntity(state, static_cast<double>(particleCount));
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_Particles_Simulate25DAttractors)->Name("Sys/Particles/Simulate25DAttractors")->Arg(10000)->Arg(20000);

void BM_Particles_Simulate20k(benchmark::State& state) { RunParticlesSimulateBench(state, 20000U); }
BENCHMARK(BM_Particles_Simulate20k)->Name("Sys/Particles/Simulate/20000");

void BM_Particles_Simulate50k(benchmark::State& state) { RunParticlesSimulateBench(state, 50000U); }
BENCHMARK(BM_Particles_Simulate50k)->Name("Sys/Particles/Simulate/50000");

void BM_Particles_SimulateAndRender20k(benchmark::State& state) { RunParticlesSimulateAndRenderBench(state, 20000U); }
BENCHMARK(BM_Particles_SimulateAndRender20k)->Name("Sys/Particles/SimulateAndRender/20000");

void BM_Particles_SimulateAndRender50k(benchmark::State& state) { RunParticlesSimulateAndRenderBench(state, 50000U); }
BENCHMARK(BM_Particles_SimulateAndRender50k)->Name("Sys/Particles/SimulateAndRender/50000");

}  // namespace
