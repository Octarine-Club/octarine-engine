#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <sol/sol.hpp>

#include "Components/CameraComponents.h"
#include "Components/CameraFollowComponent.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/ParticleEmitterComponent.h"
#include "Components/PositionComponent.h"
#include "ECS/Registry.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "General/SimRandom.h"
#include "Lua/Bindings/LuaComponentRegistry.h"
#include "Lua/Bindings/ParticleEmitterLuaBinding.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/Modules/CameraAndReplayLuaBinding.h"
#include "Renderer/RenderQueue.h"
#include "Systems/CameraFollowSystem.h"
#include "Systems/InputRecorder.h"
#include "Systems/ParticleSimulationSystem.h"
#include "Systems/RenderParticleSystem.h"
#include "TestHarness.h"

namespace {

using octarine::test::Check;
using octarine::test::CheckEq;

void TestParticlePoolLifecycleAndPhysics() {
  ParticlePool pool(64);
  pool.SetSeed(42u);

  ParticleEmitterComponent cfg{};
  cfg.minSpeed = 100.0f;
  cfg.maxSpeed = 100.0f;
  cfg.minAngleRad = 0.0f;
  cfg.maxAngleRad = 0.0f;
  cfg.gravityX = 0.0f;
  cfg.gravityY = 50.0f;
  cfg.drag = 0.0f;
  cfg.minLifetime = 0.5f;
  cfg.maxLifetime = 0.5f;
  cfg.startSize = 8.0f;
  cfg.endSize = 2.0f;

  const std::uint32_t emitted = pool.Emit(10.0f, 20.0f, cfg, 10);
  CheckEq(emitted, 10u, "ParticlePool emits requested burst count");
  CheckEq(pool.ActiveCount(), 10u, "ParticlePool active count matches emitted count");

  pool.Step(0.1f);
  CheckEq(pool.ActiveCount(), 10u, "Particles remain alive before lifetime expires");
  Check(std::abs(pool.X()[0] - 20.0f) < 0.05f, "Particle x integrates horizontal velocity");
  Check(std::abs(pool.Y()[0] - 20.5f) < 0.05f, "Particle y integrates gravity");

  // Expire all particles
  pool.Step(0.25f);
  pool.Step(0.25f);
  CheckEq(pool.ActiveCount(), 0u, "Expired particles are compacted out of ParticlePool");
}

void TestBurstAndContinuousEmissionCaps() {
  Registry registry;
  auto& pool = registry.Set<ParticlePool>(ParticlePool(32));
  pool.SetSeed(77u);

  // Per-emitter cap and oneShot burst
  const Entity burstEntity = registry.CreateEntity();
  registry.AddComponent(burstEntity, PositionComponent{glm::vec2(100.0f, 100.0f)});
  ParticleEmitterComponent burstCfg{};
  burstCfg.oneShot = true;
  burstCfg.burstCount = 50;
  burstCfg.maxParticles = 12;
  burstCfg.minLifetime = 2.0f;
  burstCfg.maxLifetime = 2.0f;
  registry.AddComponent(burstEntity, burstCfg);

  ParticleSimulationSystem sim;
  ContextFacade ctx(&registry, 1.0f / 60.0f, nullptr, nullptr);
  sim(ctx);

  CheckEq(pool.ActiveCount(), 12u, "Burst emission respects per-emitter maxParticles cap");
  Check(!registry.GetComponent<ParticleEmitterComponent>(burstEntity).enabled, "oneShot emitter disables after burst");

  // Continuous emitter with maxParticles > 0 enforces live count across frames (A11).
  const Entity cappedStream = registry.CreateEntity();
  registry.AddComponent(cappedStream, PositionComponent{glm::vec2(150.0f, 150.0f)});
  ParticleEmitterComponent cappedCfg{};
  cappedCfg.enabled = true;
  cappedCfg.emissionRate = 600.0f;
  cappedCfg.maxParticles = 5;
  cappedCfg.minLifetime = 5.0f;
  cappedCfg.maxLifetime = 5.0f;
  registry.AddComponent(cappedStream, cappedCfg);
  for (int f = 0; f < 5; ++f) {
    sim(ctx);
  }
  CheckEq(pool.CountActiveForOwner(cappedStream.id), 5u,
          "Continuous emitter maxParticles enforces live particle cap across frames");

  // Continuous emission respects pool capacity ceiling
  const Entity streamEntity = registry.CreateEntity();
  registry.AddComponent(streamEntity, PositionComponent{glm::vec2(200.0f, 200.0f)});
  ParticleEmitterComponent streamCfg{};
  streamCfg.enabled = true;
  streamCfg.emissionRate = 600.0f;  // 10 per frame @ 60Hz
  streamCfg.minLifetime = 5.0f;
  streamCfg.maxLifetime = 5.0f;
  registry.AddComponent(streamEntity, streamCfg);

  for (int f = 0; f < 10; ++f) {
    sim(ctx);
  }
  CheckEq(pool.ActiveCount(), 32u, "Continuous emission never exceeds pre-allocated ParticlePool capacity");
}

void TestZeroAllocSteadyStateAndRenderSubmission() {
  Registry registry;
  GameConfig config;
  config.windowWidth = 1280;
  config.windowHeight = 720;
  registry.Set<GameConfig>(config);

  CameraComponent camera;
  camera.viewport = {0.0f, 0.0f, 1280.0f, 720.0f};
  camera.zoom = 1.0f;
  registry.Set<CameraComponent>(camera);

  auto& pool = registry.Set<ParticlePool>(ParticlePool(1024));
  auto& queue = registry.Set<RenderQueue>(RenderQueue(4096));

  const Entity e = registry.CreateEntity();
  registry.AddComponent(e, PositionComponent{glm::vec2(640.0f, 360.0f)});
  ParticleEmitterComponent emitter{};
  emitter.enabled = true;
  emitter.emissionRate = 600.0f;
  emitter.minLifetime = 0.25f;
  emitter.maxLifetime = 0.4f;
  emitter.startSize = 6.0f;
  emitter.endSize = 1.0f;
  emitter.startAlpha = 255;
  emitter.endAlpha = 0;
  registry.AddComponent(e, emitter);

  ParticleSimulationSystem sim;
  RenderParticleSystem render;
  ContextFacade ctx(&registry, 1.0f / 60.0f, nullptr, nullptr);

  // Warmup frame initializes internal emitterQuery_
  sim(ctx);
  render(ctx);
  queue.Clear();

  const float* xPtrBefore = pool.X();
  const float* yPtrBefore = pool.Y();
  const float* agePtrBefore = pool.Age();
  const std::uint32_t capBefore = pool.Capacity();

  std::size_t maxQueued = 0;
  for (int frame = 0; frame < 120; ++frame) {
    queue.Clear();
    sim(ctx);
    render(ctx);
    maxQueued = std::max(maxQueued, queue.Size());
  }

  Check(maxQueued > 0, "RenderParticleSystem submits active particles into RenderQueue");
  CheckEq(pool.X(), xPtrBefore, "ParticlePool X buffer pointer never reallocates during steady-state");
  CheckEq(pool.Y(), yPtrBefore, "ParticlePool Y buffer pointer never reallocates during steady-state");
  CheckEq(pool.Age(), agePtrBefore, "ParticlePool Age buffer pointer never reallocates during steady-state");
  CheckEq(pool.Capacity(), capBefore, "ParticlePool capacity remains fixed across steady-state frames");
}

void TestParticlesDoNotConsumeSimRandom() {
  sim_random::Seed(987654321u);
  const std::uint32_t expectedNext = sim_random::NextU32();

  sim_random::Seed(987654321u);
  ParticlePool pool(512);
  ParticleEmitterComponent cfg{};
  cfg.spawnRadius = 32.0f;
  cfg.minSpeed = 10.0f;
  cfg.maxSpeed = 200.0f;
  cfg.minLifetime = 0.2f;
  cfg.maxLifetime = 1.0f;

  static_cast<void>(pool.Emit(0.0f, 0.0f, cfg, 500));
  pool.Step(0.016f);

  const std::uint32_t actualNext = sim_random::NextU32();
  CheckEq(actualNext, expectedNext, "Emitting and stepping particles does NOT advance SimRandom::NextU32()");
}

void TestCameraTraumaDecayAndShakeScaleSuppression() {
  Registry registry;
  GameConfig config;
  config.windowWidth = 800;
  config.windowHeight = 600;
  config.playableAreaWidth = 2000.0f;
  config.playableAreaHeight = 1500.0f;
  registry.Set<GameConfig>(config);

  CameraComponent camera;
  camera.zoom = 1.0f;
  camera.viewport = {0.0f, 0.0f, 800.0f, 600.0f};
  registry.Set<CameraComponent>(camera);

  auto& shake = CameraShakeState::Ensure(registry);
  shake.traumaDecay = 1.0f;
  shake.maxOffsetPx = 20.0f;
  shake.maxRotationRad = 0.05f;
  shake.AddTrauma(0.8f);
  shake.AddKick(12.0f, -8.0f, 10.0f);

  const Entity followed = registry.CreateEntityWithBundle(
      PositionComponent{glm::vec2(1000.0f, 750.0f)},
      GlobalTransformComponent{glm::vec2(1000.0f, 750.0f), glm::vec2(1.0f, 1.0f), 0.0f}, CameraFollowComponent{});

  ContextFacade ctx(&registry, 0.05f, nullptr, nullptr);
  ctx.SetEntity(followed);
  CameraFollowSystem followSystem;
  CameraShakeSystem shakeSystem;
  followSystem(ctx, registry.GetComponent<PositionComponent>(followed),
               registry.GetComponent<CameraFollowComponent>(followed));
  shakeSystem(ctx);

  const auto& camShaken = registry.Get<CameraComponent>();
  const bool viewportMoved = (camShaken.viewport.x != 600.0f) || (camShaken.viewport.y != 450.0f);
  Check(viewportMoved, "Camera trauma/kick offsets Presentation camera viewport");
  CheckEq(registry.GetComponent<PositionComponent>(followed).value.x, 1000.0f,
          "Camera shake never mutates gameplay entity PositionComponent.x");
  CheckEq(registry.GetComponent<GlobalTransformComponent>(followed).position.x, 1000.0f,
          "Camera shake never mutates gameplay entity GlobalTransformComponent.x");

  // Reduced-motion accessibility suppression: shakeScale == 0.0f suppresses all offset/rotation.
  shake.SetShakeScale(0.0f);
  shake.AddTrauma(1.0f);
  shake.AddKick(25.0f, 25.0f, 10.0f);
  followSystem(ctx, registry.GetComponent<PositionComponent>(followed),
               registry.GetComponent<CameraFollowComponent>(followed));
  shakeSystem(ctx);

  const auto& camSuppressed = registry.Get<CameraComponent>();
  CheckEq(shake.offsetX, 0.0f, "shakeScale == 0 suppresses offsetX");
  CheckEq(shake.offsetY, 0.0f, "shakeScale == 0 suppresses offsetY");
  CheckEq(shake.rotationRad, 0.0f, "shakeScale == 0 suppresses rotationRad");
  CheckEq(camSuppressed.viewport.x, 600.0f, "shakeScale == 0 keeps viewport.x unshaken");
  CheckEq(camSuppressed.viewport.y, 450.0f, "shakeScale == 0 keeps viewport.y unshaken");

  // Static camera (no CameraFollowSystem run): CameraShakeSystem must not drift viewport across frames.
  shake.Reset();
  registry.Get<CameraComponent>().viewport = {100.0f, 200.0f, 800.0f, 600.0f};
  shake.SetShakeScale(1.0f);
  shake.AddTrauma(0.6f);
  shake.AddKick(10.0f, -5.0f, 10.0f);
  for (int i = 0; i < 60; ++i) {
    shakeSystem(ctx);
  }
  Check(std::abs(registry.Get<CameraComponent>().viewport.x - 100.0f) < 1e-3f,
        "Static camera viewport.x settles back without drift after shake decay");
  Check(std::abs(registry.Get<CameraComponent>().viewport.y - 200.0f) < 1e-3f,
        "Static camera viewport.y settles back without drift after shake decay");

  // Trauma decays monotonically to 0.
  shake.SetShakeScale(1.0f);
  for (int i = 0; i < 40; ++i) {
    shake.Update(0.05f);
  }
  CheckEq(shake.GetTrauma(), 0.0f, "Camera trauma decays cleanly to 0");
  CheckEq(shake.offsetX, 0.0f, "Camera offsetX settles to 0 after decay");
  CheckEq(shake.offsetY, 0.0f, "Camera offsetY settles to 0 after decay");
}

class MinimalLuaBindingContext final : public LuaBindingContext {
 public:
  explicit MinimalLuaBindingContext(Registry* reg, std::string saveDir = {})
      : registry_(reg), saveDir_(std::move(saveDir)) {}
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
  std::string GetSaveDataPath() override { return saveDir_; }
  void RequestQuit() override {}

 private:
  Registry* registry_ = nullptr;
  std::string saveDir_{};
  EngineContext engineCtx_{};
};

void TestLuaCameraAndParticleBindings() {
  Registry registry;
  registry.Set<ParticlePool>(ParticlePool(256));

  const auto tmpSaveDir = std::filesystem::temp_directory_path() / "octarine_particle_lua_save_test";
  std::error_code ec;
  std::filesystem::remove_all(tmpSaveDir, ec);
  std::filesystem::create_directories(tmpSaveDir, ec);

  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::table);
  MinimalLuaBindingContext ctx(&registry, tmpSaveDir.string());
  LuaModuleBinding<CameraAndReplayModule>::install(lua, ctx);
  LuaModuleBinding<ParticlesModule>::install(lua, ctx);
  LuaBinding<ParticleEmitterComponent>::bindUsertype(lua);

  lua.script(R"(
    camera.add_trauma(0.5)
    camera.add_kick(4.0, -2.0, 12.0)
    camera.set_shake_scale(0.25)
    assert(math.abs(camera.get_trauma() - 0.5) < 0.001)
    assert(math.abs(camera.get_shake_scale() - 0.25) < 0.001)
    local ox, oy = camera.get_offset()
    assert(type(ox) == "number" and type(oy) == "number")
    assert(type(camera.get_rotation()) == "number")
    camera.set_shake_config({
      max_offset_px = 18.0,
      max_rotation_rad = 0.05,
      trauma_decay = 2.0,
      noise_frequency = 12.0,
    })
    camera.reset_shake()
    assert(camera.get_trauma() == 0.0)

    particles.set_seed(12345)
    assert(particles.capacity() == 256)
    local emitted = particles.emit_burst_at(50, 60, {
      min_speed = 10,
      max_speed = 20,
      min_lifetime = 1.0,
      max_lifetime = 1.0,
      start_size = 5,
      end_size = 1,
      drag = 2.0,
      texture_asset_id = "missing_tex"
    }, 15)
    assert(emitted == 15)
    assert(particles.active_count() == 15)
    particles.clear()
    assert(particles.active_count() == 0)
  )");

  const Entity e = registry.CreateEntity();
  ParticleEmitterComponent emitter{};
  emitter.minLifetime = 1.0f;
  emitter.maxLifetime = 1.0f;
  emitter.startSize = 6.0f;
  emitter.endSize = 2.0f;
  emitter.drag = 3.0f;
  emitter.textureAssetId = "spark_tex";
  registry.AddComponent<PositionComponent>(e, PositionComponent{glm::vec2{10.0f, 20.0f}});
  registry.AddComponent<ParticleEmitterComponent>(e, emitter);
  lua["test_entity"] = e;
  lua["test_emitter"] = &registry.GetComponent<ParticleEmitterComponent>(e);
  lua.script(R"(
    test_emitter.blend_mode = "add"
    assert(test_emitter.blend_mode == "add")
    test_emitter.material_id = 3
    assert(test_emitter.material_id == 3)
    test_emitter.texture_asset_id = "other_tex"
    assert(test_emitter.texture_asset_id == "other_tex")
    assert(particles.emit_burst(test_entity, 6) == 6)
    assert(particles.emit_burst(test_entity, 0) == 0)
  )");
  CheckEq(registry.Get<ParticlePool>().ActiveCount(), 6u, "Lua particles.emit_burst emits from entity");
  Check(registry.GetComponent<ParticleEmitterComponent>(e).textureId != 0u,
        "Mutating texture_asset_id via Lua re-resolves textureId cleanly");

  // Exercise drag physics, ResolveTexture cache hit/miss, GlobalTransform origin, and RenderParticleSystem culling.
  auto& pool = registry.Get<ParticlePool>();
  const std::uint32_t texId1 = pool.ResolveTexture(nullptr, "spark_tex");
  const std::uint32_t texId2 = pool.ResolveTexture(nullptr, "spark_tex");
  Check(texId1 != 0u && texId1 == texId2, "ResolveTexture caches asset hash cleanly");
  Check(pool.GetTextureSlot(0u) == nullptr, "GetTextureSlot(0) returns nullptr");
  Check(pool.GetTextureSlot(texId1) != nullptr, "GetTextureSlot(valid) returns slot");
  pool.ClearAll();
  Check(pool.GetTextureSlot(texId1) == nullptr, "ClearAll clears cached texture slots to prevent stale pointers");

  const Entity fixedE = registry.CreateEntity();
  GlobalTransformComponent gtc{};
  gtc.position = {5000.0f, 5000.0f};
  registry.AddComponent<GlobalTransformComponent>(fixedE, gtc);
  ParticleEmitterComponent fixedEmitter{};
  fixedEmitter.isFixed = true;
  fixedEmitter.startSize = 0.0f;
  fixedEmitter.endSize = 0.0f;
  fixedEmitter.burstCount = 2u;
  registry.AddComponent<ParticleEmitterComponent>(fixedE, fixedEmitter);

  ParticleSimulationSystem simSys;
  registry.Set<RenderQueue>(RenderQueue{});
  registry.Set<CameraComponent>(CameraComponent{});
  ContextFacade simCtx(&registry, 0.05f, nullptr, nullptr);
  simSys(simCtx);
  RenderParticleSystem renderSys;
  renderSys(simCtx);
  registry.ValidateInvariants();

  // Exercise Lua replay bindings roundtrip and sandbox enforcement (A1).
  lua.script(R"(
    assert(not replay.is_recording())
    assert(not replay.is_playing_back())
    assert(replay.get_tick() == 0)
    assert(not replay.start_recording("../escape.octreplay"))
    assert(not replay.start_playback("../escape.octreplay"))
    assert(replay.start_recording("binding_test.octreplay", { seed = 77, fixed_step_dt = 0.016, initial_scene = "intro" }))
    assert(replay.is_recording())
    assert(replay.stop_recording())
    assert(not replay.is_recording())
    assert(replay.start_playback("binding_test.octreplay"))
    assert(replay.is_playing_back())
    replay.stop_playback()
    assert(not replay.is_playing_back())
  )");
  std::filesystem::remove_all(tmpSaveDir, ec);

  Check(std::abs(registry.Get<CameraShakeState>().GetShakeScale() - 0.25f) < 0.001f,
        "Lua camera.set_shake_scale updates CameraShakeState");
}

}  // namespace

OCTARINE_TEST_SUITE(ParticleSystemTest) {
  TestParticlePoolLifecycleAndPhysics();
  TestBurstAndContinuousEmissionCaps();
  TestZeroAllocSteadyStateAndRenderSubmission();
  TestParticlesDoNotConsumeSimRandom();
  TestCameraTraumaDecayAndShakeScaleSuppression();
  TestLuaCameraAndParticleBindings();
  return octarine::test::ReportSummary("ParticleSystemTest");
}
