#include <sol/sol.hpp>
#include <string>
#include <utility>
#include <vector>

#include "Components/ParticleEmitterAttachment.h"
#include "ECS/Query.h"
#include "ECS/Registry.h"
#include "Game/EngineContext.h"
#include "Lua/Bindings/ParticleEmitterLuaBinding.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/Particles/ParticlePresetLoader.h"
#include "Renderer/RenderQueue.h"
#include "Systems/ParticleSimulationSystem.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/RenderParticleSystem.h"
#include "TestHarness.h"

namespace {

using octarine::test::Check;
using octarine::test::CheckEq;

class MinimalLuaBindingContext final : public LuaBindingContext {
 public:
  explicit MinimalLuaBindingContext(Registry* reg) : registry_(reg) {}
  [[nodiscard]] Registry* GetRegistry() const override { return registry_; }
  [[nodiscard]] SDL_Renderer* GetRenderer() const override { return nullptr; }
  EngineContext& GetContext() override { return engineCtx_; }
  void LoadScene(const std::string&) override {}
  void ReloadScene() override {}
  void StopScene() override {}
  void TrackSceneAssets(const std::vector<std::string>&) override {}
  [[nodiscard]] bool IsBakeMode() const override { return false; }
  void RecordBakeValidationFailures(int) override {}
  [[nodiscard]] std::string GetProjectPath() const override { return {}; }
  std::string GetSaveDataPath() override { return {}; }
  void RequestQuit() override {}

 private:
  Registry* registry_ = nullptr;
  EngineContext engineCtx_{};
};

void TestParticlesV2SwitchoverSmoke() {
  Registry registry;
  registry.Set<RenderQueue>(RenderQueue(256U));
  auto& world = octarine::particles::ParticleWorld::Ensure(registry, 256U);

  const auto loaded = octarine::particles::LoadPresetsFromBuffer(
      world, "smoke.particles.lua", "return { smoke = { burst_count = 4, lifetime = { 0.5, 0.5 } } }");
  Check(loaded.ok && loaded.loadedCount == 1U, "ParticlePresetLoader parses data-only .particles.lua smoke preset");

  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table);
  MinimalLuaBindingContext ctx(&registry);
  LuaModuleBinding<ParticlesModule>::install(lua, ctx);
  LuaBinding<octarine::particles::ParticleEmitterAttachment>::bindUsertype(lua);

  lua.script("assert(particles.burst('smoke', 10, 20) == 4)");
  CheckEq(world.ActiveParticleCount(), 4U, "Lua particles.burst spawns via ParticleWorld v2");

  ParticleSimulationSystem simSys;
  RenderParticleSystem renderSys;
  registry.RegisterBulkSystem(simSys);
  registry.RegisterBulkSystem(renderSys);
  registry.Update(0.016F);
  CheckEq(world.ActiveParticleCount(), 4U, "ParticleSimulationSystem steps ParticleWorld v2 cleanly");
}

}  // namespace

OCTARINE_TEST_SUITE(ParticleSystemTest) {
  TestParticlesV2SwitchoverSmoke();
  return octarine::test::ReportSummary("ParticleSystemTest");
}
