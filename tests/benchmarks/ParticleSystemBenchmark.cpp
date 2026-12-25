#include <benchmark/benchmark.h>

#include <cstdint>

#include "BenchCommon.h"
#include "Components/CameraComponents.h"
#include "Components/ParticleEmitterComponent.h"
#include "ECS/Registry.h"
#include "Game/GameConfig.h"
#include "Renderer/RenderQueue.h"
#include "Systems/ParticleSimulationSystem.h"
#include "Systems/RenderParticleSystem.h"

namespace {

constexpr std::uint32_t kBenchmarkParticleCount = 20000;
constexpr float kFixedStepDt = 1.0f / 60.0f;

ParticleEmitterComponent MakeBenchmarkEmitterConfig() {
  ParticleEmitterComponent cfg{};
  cfg.spawnRadius = 300.0f;
  cfg.minSpeed = 10.0f;
  cfg.maxSpeed = 90.0f;
  cfg.gravityY = 40.0f;
  cfg.drag = 0.25f;
  cfg.minLifetime = 600.0f;  // Stay alive throughout benchmark iterations
  cfg.maxLifetime = 600.0f;
  cfg.startSize = 6.0f;
  cfg.endSize = 2.0f;
  cfg.startR = 255;
  cfg.startG = 200;
  cfg.startB = 120;
  cfg.startAlpha = 255;
  cfg.endR = 180;
  cfg.endG = 60;
  cfg.endB = 40;
  cfg.endAlpha = 64;
  cfg.layer = 50;
  return cfg;
}

void BM_Particles_Simulate20k(benchmark::State& state) {
  ParticlePool pool(kBenchmarkParticleCount + 64);
  pool.SetSeed(12345u);
  const ParticleEmitterComponent cfg = MakeBenchmarkEmitterConfig();
  static_cast<void>(pool.Emit(640.0f, 360.0f, cfg, kBenchmarkParticleCount));

  // Warmup
  pool.Step(kFixedStepDt);

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(static_cast<double>(kBenchmarkParticleCount));

  for (auto _ : state) {
    pool.Step(kFixedStepDt);
    benchmark::DoNotOptimize(pool.ActiveCount());
  }

  allocScope.Stop();
  hwScope.Stop();

  bench::ReportPerEntity(state, static_cast<double>(kBenchmarkParticleCount));
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_Particles_Simulate20k)->Name("Sys/Particles/Simulate/20000");

void BM_Particles_SimulateAndRender20k(benchmark::State& state) {
  Registry registry;
  GameConfig gameCfg{};
  gameCfg.windowWidth = 1280;
  gameCfg.windowHeight = 720;
  registry.Set<GameConfig>(gameCfg);

  CameraComponent cam{};
  cam.viewport = {0.0f, 0.0f, 1280.0f, 720.0f};
  cam.zoom = 1.0f;
  registry.Set<CameraComponent>(cam);

  auto& pool = registry.Set<ParticlePool>(ParticlePool(kBenchmarkParticleCount + 64));
  pool.SetSeed(12345u);
  auto& queue = registry.Set<RenderQueue>(RenderQueue(kBenchmarkParticleCount + 1024));
  queue.SetLayerYSort(50, false);

  const ParticleEmitterComponent cfg = MakeBenchmarkEmitterConfig();
  static_cast<void>(pool.Emit(640.0f, 360.0f, cfg, kBenchmarkParticleCount));

  RenderParticleSystem renderSystem;
  ContextFacade ctx(&registry, kFixedStepDt, nullptr, nullptr);

  // Warmup pass populates RenderQueue sort scratch buffers so AllocScope measures pure steady-state.
  queue.Clear();
  pool.Step(kFixedStepDt);
  renderSystem(ctx);
  queue.Sort();

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(static_cast<double>(kBenchmarkParticleCount));

  for (auto _ : state) {
    queue.Clear();
    pool.Step(kFixedStepDt);
    renderSystem(ctx);
    queue.Sort();
    benchmark::DoNotOptimize(queue.Size());
  }

  allocScope.Stop();
  hwScope.Stop();

  bench::ReportPerEntity(state, static_cast<double>(kBenchmarkParticleCount));
  bench::ReportRenderQueue(state, queue);
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_Particles_SimulateAndRender20k)->Name("Sys/Particles/SimulateAndRender/20000");

}  // namespace
