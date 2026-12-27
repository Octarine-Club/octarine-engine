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
#include "Systems/RenderParticleSystem.h"

namespace {

using octarine::BlendMode;
using octarine::particles::BurstParams;
using octarine::particles::ColorKeyframe;
using octarine::particles::CurveInterp;
using octarine::particles::EffectId;
using octarine::particles::EmitShapeType;
using octarine::particles::EmitterLayerDef;
using octarine::particles::FloatKeyframe;
using octarine::particles::ParticleEffectDef;
using octarine::particles::ParticleEffectRegistry;
using octarine::particles::ParticleWorld;

constexpr float kFixedStepDt = 1.0F / 60.0F;
constexpr std::uint32_t kStaggerFrames = 90U;  // 1.5 s lifetime at 60 Hz for continuous steady-state compaction/respawn
constexpr std::uint32_t kBenchBlocks = 384U;   // 98,304 particle arena capacity (ample headroom for 50k + FIFO waves)
constexpr std::uint32_t kBenchHeightBlocks = 16U;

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

struct ParticleBenchFixture {
  Registry registry{};
  ParticleSimulationSystem simSystem{};
  RenderParticleSystem renderSystem{};
  EffectId fxId{};
  BurstParams originBurst{};

  explicit ParticleBenchFixture(const std::uint32_t targetCount) {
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

    auto& world = registry.Set<ParticleWorld>(ParticleWorld(kBenchBlocks, kBenchHeightBlocks));
    world.SetSeed(12345U);
    fxId = world.Effects().UpsertEffect("bench_visible", MakeBoundedVisibleEffect());

    originBurst.x = 640.0F;
    originBurst.y = 360.0F;

    // Pre-fill in kStaggerFrames FIFO cohorts so every steady-state frame exercises real
    // expiration, swap-pop compaction, O(1) block free-list reuse, and continuous respawn.
    ContextFacade ctx(&registry, kFixedStepDt, nullptr, nullptr);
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

  void RefillToTarget(const std::uint32_t targetCount) noexcept {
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
  ContextFacade ctx(&fixture.registry, kFixedStepDt, nullptr, nullptr);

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
  ContextFacade ctx(&fixture.registry, kFixedStepDt, nullptr, nullptr);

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

void BM_Particles_Simulate20k(benchmark::State& state) { RunParticlesSimulateBench(state, 20000U); }
BENCHMARK(BM_Particles_Simulate20k)->Name("Sys/Particles/Simulate/20000");

void BM_Particles_Simulate50k(benchmark::State& state) { RunParticlesSimulateBench(state, 50000U); }
BENCHMARK(BM_Particles_Simulate50k)->Name("Sys/Particles/Simulate/50000");

void BM_Particles_SimulateAndRender20k(benchmark::State& state) { RunParticlesSimulateAndRenderBench(state, 20000U); }
BENCHMARK(BM_Particles_SimulateAndRender20k)->Name("Sys/Particles/SimulateAndRender/20000");

void BM_Particles_SimulateAndRender50k(benchmark::State& state) { RunParticlesSimulateAndRenderBench(state, 50000U); }
BENCHMARK(BM_Particles_SimulateAndRender50k)->Name("Sys/Particles/SimulateAndRender/50000");

}  // namespace
