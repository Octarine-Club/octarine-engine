#include <benchmark/benchmark.h>

#include "Systems/Particles/ParticleEffectDef.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/Particles/ParticleWorldSim.h"

namespace {

void BM_Particles_SimulateV2Smoke(benchmark::State& state) {
  octarine::particles::ParticleWorld world(256U, 64U);
  octarine::particles::ParticleEffectDef def{};
  def.layerCount = 1U;
  def.layers[0] = octarine::particles::EmitterLayerDef::MakeDefault();
  def.layers[0].burstCount = 256U;
  def.layers[0].lifetime = {60.0F, 60.0F};
  const auto id = world.Effects().UpsertEffect("smoke", def);
  static_cast<void>(world.Burst(id, {}));
  for (auto _ : state) {
    octarine::particles::StepWithClocks(world, 1.0F / 60.0F, 1.0F / 60.0F, nullptr);
    benchmark::DoNotOptimize(world.ActiveParticleCount());
  }
}

BENCHMARK(BM_Particles_SimulateV2Smoke)->Name("Sys/Particles/Simulate/Smoke");

}  // namespace
