#include <SDL3/SDL.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <sol/sol.hpp>
#include <thread>
#include <type_traits>
#include <vector>

#include "AssetManager/AssetManager.h"
#include "Components/AnimationComponent.h"
#include "Components/CameraComponents.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/ParticleEmitterAttachment.h"
#include "Components/PositionComponent.h"
#include "Components/SpriteComponent.h"
#include "Components/ViewportInfo.h"
#include "ECS/Context.h"
#include "ECS/Registry.h"
#include "Engine/FrameLoop.h"
#include "EventBus/EventBus.h"
#include "Game/EngineOptions.h"
#include "Game/GameConfig.h"
#include "General/SimRandom.h"
#include "General/ThreadPool.h"
#include "Renderer/RenderQueue.h"
#include "Renderer/SpriteRenderCache.h"
#include "Systems/AnimationSystem.h"
#include "Systems/InputSystem.h"
#include "Systems/Particles/ParticleEffectDef.h"
#include "Systems/Particles/ParticleTypes.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/Particles/ParticleWorldRender.h"
#include "Systems/Particles/ParticleWorldSim.h"
#include "Systems/RenderPrimitiveSystem.h"
#include "Systems/RenderSpriteSystem.h"
#include "Systems/TransformSystem.h"
#include "Systems/VelocityIntegrationSystem.h"
#include "TestHarness.h"

namespace {

using octarine::BlendMode;
using octarine::particles::AttractorDesc;
using octarine::particles::AttractorHandle;
using octarine::particles::BakedColorLut;
using octarine::particles::BakedFloatLut;
using octarine::particles::BurstParams;
using octarine::particles::ColorKeyframe;
using octarine::particles::CurveInterp;
using octarine::particles::EffectAuthoringData;
using octarine::particles::EffectId;
using octarine::particles::EmitShapeType;
using octarine::particles::EmitterClock;
using octarine::particles::EmitterLayerDef;
using octarine::particles::FloatKeyframe;
using octarine::particles::ParticleBlock2D;
using octarine::particles::ParticleBlockHeight;
using octarine::particles::ParticleEffectDef;
using octarine::particles::ParticleEffectRegistry;
using octarine::particles::ParticleEmitterAttachment;
using octarine::particles::ParticleHandle;
using octarine::particles::ParticleRenderMode;
using octarine::particles::ParticleWorld;
using octarine::particles::RenderParticleWorld;
using octarine::particles::SpawnParams;
using octarine::particles::StepParticleWorld;
using octarine::particles::StepWithClocks;
using octarine::particles::VertexColorMode;
using octarine::test::Check;
using octarine::test::CheckEq;

bool NearlyEqual(const float a, const float b, const float eps = 1e-3F) { return std::abs(a - b) <= eps; }

ParticleEffectDef MakeSingleLayerEffect(const EmitterLayerDef& layer, const EmitterClock clock = EmitterClock::Sim) {
  ParticleEffectDef def = ParticleEffectDef::MakeDefault();
  def.layerCount = 1U;
  def.clock = clock;
  def.layers[0] = layer;
  return def;
}

void SetupCameraAndConfig(Registry& registry) {
  GameConfig cfg;
  cfg.windowWidth = 1280;
  cfg.windowHeight = 720;
  registry.Set<GameConfig>(cfg);
  CameraComponent cam{};
  cam.viewport = {0.0F, 0.0F, 1280.0F, 720.0F};
  cam.zoom = 1.0F;
  registry.Set<CameraComponent>(cam);
}

void TestComponentAndArenaLayoutInvariants() {
  static_assert(sizeof(ParticleEmitterAttachment) == 24U);
  static_assert(std::is_standard_layout_v<ParticleEmitterAttachment>);
  static_assert(std::is_trivially_copyable_v<ParticleEmitterAttachment>);
  static_assert(sizeof(ParticleBlock2D) == 9216U);
  static_assert(sizeof(ParticleBlockHeight) == 2048U);
  static_assert(std::is_trivially_copyable_v<EmitterLayerDef>);
  static_assert(std::is_trivially_copyable_v<ParticleEffectDef>);

  ParticleEmitterAttachment att{};
  CheckEq(sizeof(att), static_cast<std::size_t>(24U), "ParticleEmitterAttachment is exactly 24 bytes");
  Check(att.AutoPlay() && att.Enabled() && !att.StopOnDestroy(), "Default attachment flags match 0x05");
  att.SetStopOnDestroy(true);
  att.SetAutoPlay(false);
  Check(!att.AutoPlay() && att.StopOnDestroy() && att.Enabled(), "Attachment flag setters toggle cleanly");
}

void TestBakedLutsLinearSteppedAndGuard() {
  BakedFloatLut linearLut{};
  const std::vector<FloatKeyframe> keys = {{0.0F, 0.0F}, {0.5F, 1.0F}, {1.0F, 0.25F}};
  ParticleEffectRegistry::BakeFloatLut(keys, CurveInterp::Linear, linearLut);
  Check(NearlyEqual(linearLut.samples[64], linearLut.samples[63], 1e-6F), "Float LUT guard samples[64] == samples[63]");
  Check(NearlyEqual(linearLut.Sample(0.0F), 0.0F, 0.02F), "Linear float LUT t=0");
  Check(NearlyEqual(linearLut.Sample(0.5F), 1.0F, 0.02F), "Linear float LUT t=0.5");
  Check(NearlyEqual(linearLut.Sample(1.0F), 0.25F, 0.02F), "Linear float LUT t=1.0 (guard path)");
  Check(NearlyEqual(linearLut.Sample(-5.0F), 0.0F, 0.02F), "Linear float LUT clamps negative t");
  Check(NearlyEqual(linearLut.Sample(9.0F), 0.25F, 0.02F), "Linear float LUT clamps t > 1");

  BakedFloatLut stepLut{};
  const std::vector<FloatKeyframe> stepKeys = {{0.0F, 1.0F}, {0.5F, 4.0F}, {1.0F, 8.0F}};
  ParticleEffectRegistry::BakeFloatLut(stepKeys, CurveInterp::Step, stepLut);
  Check(NearlyEqual(stepLut.Sample(0.25F), 1.0F, 1e-5F), "Stepped float LUT holds 1.0 before step");
  Check(NearlyEqual(stepLut.Sample(0.75F), 4.0F, 1e-5F), "Stepped float LUT jumps sharply to 4.0 after step");

  BakedColorLut colorLut{};
  const std::vector<ColorKeyframe> colKeys = {
      {0.0F, SDL_FColor{1.0F, 0.0F, 0.0F, 1.0F}},
      {1.0F, SDL_FColor{0.0F, 1.0F, 0.5F, 0.0F}},
  };
  ParticleEffectRegistry::BakeColorLut(colKeys, CurveInterp::Linear, colorLut);
  Check(NearlyEqual(colorLut.samples[64].g, colorLut.samples[63].g, 1e-6F),
        "Color LUT guard samples[64] == samples[63]");
  const SDL_FColor mid = colorLut.Sample(0.5F);
  Check(NearlyEqual(mid.r, 0.5F, 0.02F) && NearlyEqual(mid.g, 0.5F, 0.02F) && NearlyEqual(mid.a, 0.5F, 0.02F),
        "Color LUT interpolates midpoint cleanly");
}

void TestBlockArenaCompactionAndSimRandomIsolation() {
  sim_random::Seed(135792468U);
  const std::uint32_t expectedSimRng = sim_random::NextU32();
  sim_random::Seed(135792468U);

  ParticleWorld world(16U, 8U);
  world.SetSeed(42U);

  EmitterLayerDef layer = EmitterLayerDef::MakeDefault();
  layer.burstCount = 300U;  // Spans 2 blocks (256 + 44)
  layer.lifetime = {0.2F, 0.2F};
  layer.speed = {50.0F, 50.0F};
  const EffectId fx = world.Effects().UpsertEffect("spark", MakeSingleLayerEffect(layer));

  BurstParams bp{};
  bp.x = 100.0F;
  bp.y = 200.0F;
  const std::uint32_t spawned = world.Burst(fx, bp);
  CheckEq(spawned, 300U, "Burst spawns across multiple 256-particle blocks");
  CheckEq(world.ActiveParticleCount(), 300U, "ActiveParticleCount tracks 300 particles");
  CheckEq(world.ActiveBlockCount(), 2U, "300 particles occupy exactly 2 blocks");

  StepWithClocks(world, 0.1F, 0.1F, nullptr);
  CheckEq(world.ActiveParticleCount(), 300U, "Particles stay alive mid-lifetime");

  StepWithClocks(world, 0.15F, 0.15F, nullptr);
  CheckEq(world.ActiveParticleCount(), 0U, "All expired particles compacted out");
  CheckEq(world.ActiveBlockCount(), 0U, "Empty blocks returned to free list O(1)");

  // ClearActive preserves EffectRegistry
  static_cast<void>(world.Burst(fx, bp));
  CheckEq(world.ActiveParticleCount(), 300U, "Re-burst succeeds after reclamation");
  world.ClearActive();
  CheckEq(world.ActiveParticleCount(), 0U, "ClearActive empties live particles");
  Check(world.Effects().FindEffect("spark") == fx, "ClearActive preserves EffectRegistry definitions");

  // Emitter auto-reclaim on Stop() + empty
  SpawnParams sp{};
  sp.x = 10.0F;
  sp.y = 10.0F;
  sp.autoBurst = true;
  const ParticleHandle handle = world.Spawn(fx, sp);
  Check(world.IsAlive(handle), "Spawned emitter handle is alive");
  world.Stop(handle);
  Check(world.IsAlive(handle), "Stopped emitter stays alive while particles remain");
  StepWithClocks(world, 0.25F, 0.25F, nullptr);
  Check(!world.IsAlive(handle), "Stopped emitter auto-reclaims once activeParticles == 0");
  CheckEq(world.ActiveEmitterCount(), 0U, "ActiveEmitterCount drops to 0 after auto-reclaim");

  // SimRandom must be completely untouched
  const std::uint32_t actualSimRng = sim_random::NextU32();
  CheckEq(actualSimRng, expectedSimRng, "ParticleWorld v2 never perturbs SimRandom");
}

void TestAllSixEmitShapes() {
  ParticleWorld world(16U, 4U);
  world.SetSeed(99U);

  const auto runShape = [&](const char* name, const EmitterLayerDef& layer) {
    world.ClearActive();
    const EffectId id = world.Effects().UpsertEffect(name, MakeSingleLayerEffect(layer));
    BurstParams bp{};
    bp.x = 500.0F;
    bp.y = 400.0F;
    bp.explicitCount = 64U;
    static_cast<void>(world.Burst(id, bp));
    return world.ActiveBlocks()[0];
  };

  // Point
  {
    EmitterLayerDef l = EmitterLayerDef::MakeDefault();
    l.shapeType = EmitShapeType::Point;
    const std::uint16_t b = runShape("sh_point", l);
    Check(NearlyEqual(world.Blocks2D()[b].x[0], 500.0F) && NearlyEqual(world.Blocks2D()[b].y[0], 400.0F),
          "Point shape spawns at exact origin");
  }
  // Circle
  {
    EmitterLayerDef l = EmitterLayerDef::MakeDefault();
    l.shapeType = EmitShapeType::Circle;
    l.shapeRadius = 40.0F;
    const std::uint16_t b = runShape("sh_circle", l);
    bool allInside = true;
    for (std::uint16_t i = 0U; i < world.Headers()[b].count; ++i) {
      const float dx = world.Blocks2D()[b].x[i] - 500.0F;
      const float dy = world.Blocks2D()[b].y[i] - 400.0F;
      if (std::hypot(dx, dy) > 40.05F) allInside = false;
    }
    Check(allInside, "Circle shape spawns strictly within radius");
  }
  // Ring (perimeter when innerRadius == 0)
  {
    EmitterLayerDef l = EmitterLayerDef::MakeDefault();
    l.shapeType = EmitShapeType::Ring;
    l.shapeRadius = 30.0F;
    l.shapeInnerRadius = 0.0F;
    const std::uint16_t b = runShape("sh_ring", l);
    bool onRing = true;
    for (std::uint16_t i = 0U; i < world.Headers()[b].count; ++i) {
      const float d = std::hypot(world.Blocks2D()[b].x[i] - 500.0F, world.Blocks2D()[b].y[i] - 400.0F);
      if (std::abs(d - 30.0F) > 0.05F) onRing = false;
    }
    Check(onRing, "Ring shape spawns on perimeter when innerRadius == 0");
  }
  // Box
  {
    EmitterLayerDef l = EmitterLayerDef::MakeDefault();
    l.shapeType = EmitShapeType::Box;
    l.shapeWidth = 80.0F;
    l.shapeHeight = 20.0F;
    const std::uint16_t b = runShape("sh_box", l);
    bool inBox = true;
    for (std::uint16_t i = 0U; i < world.Headers()[b].count; ++i) {
      if (std::abs(world.Blocks2D()[b].x[i] - 500.0F) > 40.05F ||
          std::abs(world.Blocks2D()[b].y[i] - 400.0F) > 10.05F) {
        inBox = false;
      }
    }
    Check(inBox, "Box shape spawns within width x height bounds");
  }
  // Line
  {
    EmitterLayerDef l = EmitterLayerDef::MakeDefault();
    l.shapeType = EmitShapeType::Line;
    l.shapeWidth = 100.0F;
    const std::uint16_t b = runShape("sh_line", l);
    bool onLine = true;
    for (std::uint16_t i = 0U; i < world.Headers()[b].count; ++i) {
      if (std::abs(world.Blocks2D()[b].x[i] - 500.0F) > 50.05F || std::abs(world.Blocks2D()[b].y[i] - 400.0F) > 0.01F) {
        onLine = false;
      }
    }
    Check(onLine, "Line shape spawns along horizontal segment");
  }
  // Cone
  {
    EmitterLayerDef l = EmitterLayerDef::MakeDefault();
    l.shapeType = EmitShapeType::Cone;
    l.shapeAngleSpread = 0.25F;
    l.speed = {100.0F, 100.0F};
    const std::uint16_t b = runShape("sh_cone", l);
    bool inCone = true;
    for (std::uint16_t i = 0U; i < world.Headers()[b].count; ++i) {
      const float ang = std::atan2(world.Blocks2D()[b].vy[i], world.Blocks2D()[b].vx[i]);
      if (std::abs(ang) > 0.26F) inCone = false;
    }
    Check(inCone, "Cone shape constrains velocity within angle spread");
  }
}

void TestHeight25DBounceShadowsAndVertexCapOverflow() {
  Registry registry;
  SetupCameraAndConfig(registry);
  RenderQueue rq(256U);

  ParticleWorld world(8U, 4U);
  world.SetSeed(7U);

  EmitterLayerDef l = EmitterLayerDef::MakeDefault();
  l.burstCount = 1U;
  l.lifetime = {2.0F, 2.0F};
  l.speed = {100.0F, 100.0F};
  l.angleRad = {0.0F, 0.0F};
  l.hasHeight = true;
  l.drawShadow = true;
  l.initialZ = {10.0F, 10.0F};
  l.initialVz = {-200.0F, -200.0F};
  l.gravityZ = -500.0F;
  l.restitution = 0.5F;
  l.groundFriction = 0.5F;
  l.zScale = 1.0F;
  l.size = {8.0F, 8.0F};
  const EffectId fx = world.Effects().UpsertEffect("shards", MakeSingleLayerEffect(l));

  BurstParams bp{};
  bp.x = 300.0F;
  bp.y = 300.0F;
  static_cast<void>(world.Burst(fx, bp));
  CheckEq(world.ActiveHeightBlockCount(), 1U, "2.5D layer allocates opt-in height block");

  // Render before bounce: z=10 -> shadow at y=300, body at y=290 (2 quads = 8 verts)
  RenderParticleWorld(world, registry, rq, false);
  CheckEq(rq.Size(), static_cast<std::size_t>(1U), "Shadow + body emit in 1 coalesced PARTICLE_BATCH");
  const auto& cmd = rq.begin()->payload.particleBatch;
  CheckEq(cmd.vertexCount, 8, "2.5D shadowed particle emits 8 vertices (shadow + body)");
  const float shadowCenterY = 0.5F * (cmd.vertices[0].position.y + cmd.vertices[2].position.y);
  const float bodyCenterY = 0.5F * (cmd.vertices[4].position.y + cmd.vertices[6].position.y);
  Check(NearlyEqual(shadowCenterY, 300.0F, 0.5F), "Ground shadow sits at ground y=300");
  Check(NearlyEqual(bodyCenterY, 290.0F, 0.5F), "2.5D body sits at y - z*zScale = 290");

  // Step until bounce occurs
  StepWithClocks(world, 0.1F, 0.1F, nullptr);
  const std::uint16_t bIdx = world.ActiveBlocks()[0];
  const std::uint16_t hIdx = world.Headers()[bIdx].heightBlockIdx;
  Check(world.BlocksHeight()[hIdx].vz[0] > 0.0F, "2.5D bounce reverses vz with restitution");
  Check(world.Blocks2D()[bIdx].vx[0] < 90.0F, "2.5D bounce applies groundFriction to horizontal velocity");

  // Bounded vertex scratch cap overflow: shrink scratch to 5 quads, emit 10 shadowed particles (20 quads needed)
  world.ClearActive();
  world.ResetTelemetryCounters();
  world.SetVertexScratchMaxQuadsForTest(5U);
  const SDL_Vertex* ptrBefore = world.VertexScratch().data();
  bp.explicitCount = 10U;
  static_cast<void>(world.Burst(fx, bp));
  rq.Clear();
  RenderParticleWorld(world, registry, rq, false);
  CheckEq(world.VertexScratch().data(), ptrBefore, "Vertex scratch NEVER reallocates on overflow");
  CheckEq(world.DroppedQuads(), 15U, "Overflow drops excess quads (20 needed - 5 cap = 15 dropped)");
}

void TestLinearAtomicEnqueueBurstOverflowAndConcurrency() {
  ParticleWorld world(32U, 4U);
  EmitterLayerDef l = EmitterLayerDef::MakeDefault();
  l.burstCount = 1U;
  l.lifetime = {1.0F, 1.0F};
  const EffectId fx = world.Effects().UpsertEffect("clash", MakeSingleLayerEffect(l));

  // Push 4,500 bursts across 4 threads (exceeds 4,096 linear staging cap by 404)
  constexpr int kThreads = 4;
  constexpr int kPerThread = 1125;  // 4 * 1125 = 4500
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&world, fx, t]() {
      for (int i = 0; i < kPerThread; ++i) {
        BurstParams bp{};
        bp.x = static_cast<float>((t * kPerThread) + i);
        bp.y = 50.0F;
        world.EnqueueBurst(fx, bp);
      }
    });
  }
  for (auto& w : workers) {
    w.join();
  }

  CheckEq(world.DroppedBursts(), 404U, "Linear staging buffer drops exactly 404 bursts past 4096");
  const std::uint32_t drained = world.DrainPendingBursts();
  CheckEq(drained, 4096U, "DrainPendingBursts spawns exactly 4096 queued bursts without wrap overwrite");

  // Verify cursor reset to 0 cleanly accepts new bursts
  BurstParams afterBp{};
  afterBp.x = 123.0F;
  afterBp.y = 456.0F;
  world.EnqueueBurst(fx, afterBp);
  CheckEq(world.DrainPendingBursts(), 1U, "Staging cursor resets to 0 after drain");
}

void Test144HzVs60HzParityAndHitstopPauseFreeze() {
  EmitterLayerDef simLayer = EmitterLayerDef::MakeDefault();
  simLayer.burstCount = 1U;
  simLayer.lifetime = {1.0F, 1.0F};
  simLayer.speed = {120.0F, 120.0F};
  simLayer.angleRad = {0.0F, 0.0F};
  simLayer.drag = 1.5F;

  ParticleWorld w60(4U, 2U);
  ParticleWorld w144(4U, 2U);
  w60.SetSeed(11U);
  w144.SetSeed(11U);
  const EffectId fx60 = w60.Effects().UpsertEffect("p", MakeSingleLayerEffect(simLayer, EmitterClock::Sim));
  const EffectId fx144 = w144.Effects().UpsertEffect("p", MakeSingleLayerEffect(simLayer, EmitterClock::Sim));

  BurstParams bp{};
  bp.x = 0.0F;
  bp.y = 0.0F;
  static_cast<void>(w60.Burst(fx60, bp));
  static_cast<void>(w144.Burst(fx144, bp));

  // Advance 0.5 seconds at 60Hz (30 frames) vs 144Hz (72 frames)
  for (int i = 0; i < 30; ++i) {
    StepWithClocks(w60, 1.0F / 60.0F, 1.0F / 60.0F, nullptr);
  }
  for (int i = 0; i < 72; ++i) {
    StepWithClocks(w144, 1.0F / 144.0F, 1.0F / 144.0F, nullptr);
  }

  const float t60 = w60.Blocks2D()[w60.ActiveBlocks()[0]].t[0];
  const float t144 = w144.Blocks2D()[w144.ActiveBlocks()[0]].t[0];
  const float vx60 = w60.Blocks2D()[w60.ActiveBlocks()[0]].vx[0];
  const float vx144 = w144.Blocks2D()[w144.ActiveBlocks()[0]].vx[0];
  Check(NearlyEqual(t60, t144, 1e-3F), "144Hz and 60Hz EmitterClock::Sim reach identical age t=0.5");
  Check(NearlyEqual(vx60, vx144, 0.1F), "Exponential drag produces refresh-rate-invariant velocity");

  // Full FrameLoop integration: verify FrameTimingState::simClockDt published BEFORE RunPresentationPass,
  // freezes on hitstop (timeScale=0) and pause, while Unscaled keeps advancing!
  Registry reg;
  auto eventBus = std::make_unique<EventBus>();
  sol::state lua;
  lua.open_libraries(sol::lib::base);
  GameConfig config;
  config.windowWidth = 1280;
  config.windowHeight = 720;
  config.GetEngineOptions().headless = false;
  config.GetEngineOptions().fixedStepDt = 1.0F / 60.0F;
  reg.Set<GameConfig>(config);
  reg.Set<RenderQueue>(RenderQueue(256U));
  reg.Set<ViewportInfo>(ViewportInfo{});
  auto& input = reg.Set<InputSystem>(InputSystem());
  input.SubscribeToEvents(eventBus, &reg);

  auto& world = reg.Set<ParticleWorld>(ParticleWorld(8U, 2U));
  const EffectId simFx = world.Effects().UpsertEffect("sim_fx", MakeSingleLayerEffect(simLayer, EmitterClock::Sim));
  const EffectId uiFx = world.Effects().UpsertEffect("ui_fx", MakeSingleLayerEffect(simLayer, EmitterClock::Unscaled));
  static_cast<void>(world.Burst(simFx, bp));
  static_cast<void>(world.Burst(uiFx, bp));

  float observedSimClockInPres = -1.0F;
  auto presHandle = reg.RegisterBulkSystem([&](const ContextFacade& ctx) {
    if (const auto* timing = ctx.GetRegistry()->TryGet<FrameTimingState>()) {
      observedSimClockInPres = timing->simClockDt;
    }
    StepParticleWorld(ctx.GetRegistry()->Get<ParticleWorld>(), *ctx.GetRegistry(), nullptr, nullptr, ctx);
  });
  reg.SetPhase(presHandle, SystemPhase::Presentation);

  FrameLoop loop(nullptr, &reg, eventBus.get(), nullptr, nullptr, lua);

  // 144Hz 0-sim-step frame: simClockDt must still be 1/144 (> 0) inside Presentation!
  const int steps1 = loop.Update(1.0F / 144.0F);
  CheckEq(steps1, 0, "144Hz frame executes 0 fixed sim steps");
  Check(NearlyEqual(observedSimClockInPres, 1.0F / 144.0F, 1e-5F),
        "FrameTimingState::simClockDt is published BEFORE RunPresentationPass");
  const float simAgeAfterStep = world.Blocks2D()[world.ActiveBlocks()[0]].t[0];
  Check(simAgeAfterStep > 0.005F, "EmitterClock::Sim advances smoothly on 0-step 144Hz frame");

  // Hitstop (timeScale == 0.0f): Sim freezes, Unscaled keeps advancing!
  reg.Get<GameConfig>().GetEngineOptions().timeScale = 0.0F;
  const float uiAgeBeforeHitstop = world.Blocks2D()[world.ActiveBlocks()[1]].t[0];
  loop.Update(0.05F);
  Check(NearlyEqual(observedSimClockInPres, 0.0F, 1e-6F), "simClockDt is 0 during hitstop (timeScale=0)");
  Check(NearlyEqual(world.Blocks2D()[world.ActiveBlocks()[0]].t[0], simAgeAfterStep, 1e-6F),
        "EmitterClock::Sim freezes immediately on hitstop");
  Check(world.Blocks2D()[world.ActiveBlocks()[1]].t[0] > uiAgeBeforeHitstop + 0.04F,
        "EmitterClock::Unscaled keeps advancing during hitstop");

  // stepFrame while timeScale == 0.0f executes 0 steps and must keep simClockDt == 0
  reg.Get<GameConfig>().GetEngineOptions().stepFrame = true;
  const int stepDuringHitstop = loop.Update(1.0F / 60.0F);
  CheckEq(stepDuringHitstop, 0, "stepFrame during hitstop executes 0 fixed steps");
  Check(NearlyEqual(observedSimClockInPres, 0.0F, 1e-6F), "stepFrame during hitstop keeps simClockDt at 0");
  reg.ValidateInvariants();
}

void TestPoliciesAttractorsAndVisibilityPredicate() {
  Registry registry;
  SetupCameraAndConfig(registry);
  RenderQueue rq(256U);

  ParticleWorld world(8U, 2U);
  world.SetSeed(5U);

  // Policies: quality tier + budget_scale + reduced_flash
  EmitterLayerDef l = EmitterLayerDef::MakeDefault();
  l.burstCount = 20U;
  l.lifetime = {1.0F, 1.0F};
  l.qualityMinTier = 2U;
  l.blendMode = BlendMode::Add;
  l.reducedFlash.countScale = 0.5F;
  l.reducedFlash.alphaScale = 0.5F;
  l.reducedFlash.hasBlendOverride = true;
  l.reducedFlash.blendOverride = BlendMode::Blend;
  const EffectId fx = world.Effects().UpsertEffect("policy_fx", MakeSingleLayerEffect(l));

  BurstParams bp{};
  bp.x = 100.0F;
  bp.y = 100.0F;
  world.SetQualityTier(1U);
  CheckEq(world.Burst(fx, bp), 0U, "QualityTier < layer.qualityMinTier gates layer out");

  world.SetQualityTier(2U);
  world.SetBudgetScale(0.5F);
  world.SetReducedFlash(true);
  // 20 * 0.5 (budget) * 0.5 (rf) = 5
  CheckEq(world.Burst(fx, bp), 5U, "BudgetScale and ReducedFlash countScale compose multiplicatively");
  RenderParticleWorld(world, registry, rq, false);
  CheckEq(rq.Size(), static_cast<std::size_t>(1U), "ReducedFlash batch emitted");
  CheckEq(rq.begin()->payload.particleBatch.blendMode, SDL_BLENDMODE_BLEND,
          "ReducedFlash overrides additive blend to standard Blend");

  // Visibility predicate culling (blocks x > 200)
  world.ClearActive();
  world.SetBudgetScale(1.0F);
  world.SetReducedFlash(false);
  bp.x = 100.0F;
  bp.explicitCount = 3U;
  static_cast<void>(world.Burst(fx, bp));
  bp.x = 500.0F;
  bp.explicitCount = 4U;
  static_cast<void>(world.Burst(fx, bp));

  float cullThresholdX = 200.0F;
  world.SetVisibilityPredicate(
      [](void* ud, const float wx, const float /*wy*/, const int /*layer*/) noexcept -> bool {
        return wx <= *static_cast<const float*>(ud);
      },
      &cullThresholdX);
  rq.Clear();
  RenderParticleWorld(world, registry, rq, false);
  CheckEq(rq.begin()->payload.particleBatch.vertexCount, 12,
          "VisibilityPredicate culls particles outside permitted region (3 visible = 12 verts)");
  world.SetVisibilityPredicate(nullptr, nullptr);

  // Attractor pull, vortex, channelMask, and killRadius
  world.ClearActive();
  EmitterLayerDef attrLayer = EmitterLayerDef::MakeDefault();
  attrLayer.burstCount = 1U;
  attrLayer.lifetime = {2.0F, 2.0F};
  attrLayer.attractorMask = 0x01U;
  const EffectId attrFx = world.Effects().UpsertEffect("wisp", MakeSingleLayerEffect(attrLayer));
  bp.x = 100.0F;
  bp.y = 100.0F;
  bp.explicitCount = 1U;
  static_cast<void>(world.Burst(attrFx, bp));

  AttractorDesc desc{};
  desc.x = 150.0F;
  desc.y = 100.0F;
  desc.strength = 400.0F;
  desc.tangentStrength = 200.0F;
  desc.radius = 200.0F;
  desc.killRadius = 5.0F;
  desc.channelMask = 0x01U;
  const AttractorHandle ah = world.AddAttractor(desc);
  Check(world.IsAttractorAlive(ah), "AttractorHandle is valid after AddAttractor");

  StepWithClocks(world, 0.1F, 0.1F, nullptr);
  const std::uint16_t b = world.ActiveBlocks()[0];
  Check(world.Blocks2D()[b].vx[0] > 0.0F && world.Blocks2D()[b].vy[0] > 0.0F,
        "Attractor applies both radial pull (+vx) and tangential vortex (+vy)");

  // Move attractor directly onto particle to trigger killRadius
  desc.x = world.Blocks2D()[b].x[0];
  desc.y = world.Blocks2D()[b].y[0];
  Check(world.UpdateAttractor(ah, desc), "UpdateAttractor succeeds");
  StepWithClocks(world, 0.016F, 0.016F, nullptr);
  CheckEq(world.ActiveParticleCount(), 0U, "Attractor killRadius kills arriving particle");
  Check(world.RemoveAttractor(ah) && !world.IsAttractorAlive(ah), "RemoveAttractor invalidates handle");
}

void TestMultiChunkBatchShaderDataFallbackAndRenderModes() {
  Registry registry;
  SetupCameraAndConfig(registry);
  RenderQueue rq(256U);
  rq.SetLayerYSort(5U, false);  // Flat VFX layer -> aggressive coalescing into 1 batch

  ParticleWorld world(256U, 4U);
  world.SetSeed(123U);

  EmitterLayerDef l = EmitterLayerDef::MakeDefault();
  l.layer = 5;
  l.lifetime = {1.0F, 1.0F};
  l.size = {4.0F, 4.0F};
  l.renderMode = ParticleRenderMode::Ring;
  l.vertexColorMode = VertexColorMode::ShaderData;
  l.materialId = 3U;  // Simulated GPU material ID
  l.colorLut.FillConstant(SDL_FColor{0.2F, 0.8F, 0.4F, 0.9F});
  const EffectId fx = world.Effects().UpsertEffect("ring_fx", MakeSingleLayerEffect(l));

  // Spawn 16,000 particles -> 64,000 verts (> 60,000 chunk split threshold!), 96,000 logical indices
  BurstParams bp{};
  bp.x = 640.0F;
  bp.y = 360.0F;
  bp.explicitCount = 16000U;
  static_cast<void>(world.Burst(fx, bp));
  CheckEq(world.ActiveParticleCount(), 16000U, "Spawned 16,000 particles for multi-chunk batch test");

  // 1) GPU backend -> ShaderData vertex packing
  RenderParticleWorld(world, registry, rq, /*rendererIsGpu=*/true);
  CheckEq(rq.Size(), static_cast<std::size_t>(1U), "16,000 particles coalesce into 1 PARTICLE_BATCH on flat layer");
  const auto& gpuCmd = rq.begin()->payload.particleBatch;
  CheckEq(gpuCmd.vertexCount, 64000, "Multi-chunk batch submits full 64,000 vertexCount");
  CheckEq(gpuCmd.indexCount, 96000, "Multi-chunk batch submits logical 96,000 indexCount (NOT capped at 90000)");
  CheckEq(gpuCmd.indices, ParticleWorld::SharedQuadIndices().data(), "Batch uses shared static quad index buffer");
  Check(NearlyEqual(gpuCmd.vertices[0].tex_coord.x, 0.0F) && NearlyEqual(gpuCmd.vertices[2].tex_coord.x, 1.0F) &&
            NearlyEqual(gpuCmd.vertices[2].tex_coord.y, 1.0F),
        "Untextured Ring/ShaderData quad emits [0, 1] tex_coords");
  // t=0 at spawn -> ShaderData packs r=t=0.0, a=0.9
  Check(NearlyEqual(gpuCmd.vertices[0].color.r, 0.0F, 1e-4F) && NearlyEqual(gpuCmd.vertices[0].color.a, 0.9F, 1e-3F),
        "ShaderData mode packs age_t into color.r on GPU backend");

  // 2) Non-GPU (Standard/Software) backend -> automatic transparent RGBA fallback
  rq.Clear();
  RenderParticleWorld(world, registry, rq, /*rendererIsGpu=*/false);
  const auto& swCmd = rq.begin()->payload.particleBatch;
  Check(NearlyEqual(swCmd.vertices[0].color.r, 0.2F, 1e-3F) && NearlyEqual(swCmd.vertices[0].color.g, 0.8F, 1e-3F),
        "Non-GPU backend automatically falls back from ShaderData to baked colorLut RGBA");

  // 3) Stretched mode + snapToPixel
  world.ClearActive();
  EmitterLayerDef stretch = EmitterLayerDef::MakeDefault();
  stretch.layer = 5;
  stretch.renderMode = ParticleRenderMode::Stretched;
  stretch.speed = {200.0F, 200.0F};
  stretch.angleRad = {0.0F, 0.0F};  // +X direction
  stretch.size = {4.0F, 4.0F};
  stretch.minStretch = 1.0F;
  stretch.stretchScale = 0.02F;  // stretch = 1 + 200*0.02 = 5.0 -> width=20, height=4
  stretch.snapToPixel = true;
  const EffectId stFx = world.Effects().UpsertEffect("spark_stretch", MakeSingleLayerEffect(stretch));
  bp.x = 100.3F;
  bp.y = 100.7F;
  bp.explicitCount = 1U;
  static_cast<void>(world.Burst(stFx, bp));
  rq.Clear();
  RenderParticleWorld(world, registry, rq, false);
  const auto& stCmd = rq.begin()->payload.particleBatch;
  const float spanX = std::abs(stCmd.vertices[1].position.x - stCmd.vertices[0].position.x);
  const float spanY = std::abs(stCmd.vertices[3].position.y - stCmd.vertices[0].position.y);
  Check(NearlyEqual(spanX, 20.0F, 0.1F) && NearlyEqual(spanY, 4.0F, 0.1F),
        "Stretched mode aligns quad along velocity without trigonometry");
}

void TestAttachmentSyncHandleControlsAndParallelDeterminism() {
  Registry registry;
  SetupCameraAndConfig(registry);
  ParticleWorld world(32U, 4U);
  world.SetSeed(31415U);

  EmitterLayerDef l = EmitterLayerDef::MakeDefault();
  l.emissionRate = 120.0F;
  l.lifetime = {0.5F, 0.5F};
  l.speed = {25.0F, 25.0F};
  const EffectId fx = world.Effects().UpsertEffect("trail", MakeSingleLayerEffect(l));

  const Entity e = registry.CreateEntity();
  registry.AddComponent(e, PositionComponent{glm::vec2(100.0F, 200.0F)});
  const ParticleHandle h = world.Attach(registry, e, fx, 5.0F, -5.0F);
  Check(world.IsAlive(h), "Attach creates live emitter handle on entity");

  world.SetTint(h, SDL_FColor{0.5F, 0.6F, 0.7F, 0.8F});
  world.SetIntensity(h, 1.5F);
  world.SetScale(h, 1.25F);
  world.SetRateScale(h, 1.0F);

  ContextFacade ctx(&registry, 1.0F / 60.0F, nullptr, nullptr);
  StepParticleWorld(world, registry, nullptr, nullptr, ctx);
  Check(world.ActiveParticleCount() > 0U, "Attached continuous emitter spawns particles on step");

  // Destroy entity -> SyncAttachments stops emitter gracefully
  registry.BlamEntity(e);
  StepParticleWorld(world, registry, nullptr, nullptr, ctx);
  for (int i = 0; i < 40; ++i) {
    StepWithClocks(world, 1.0F / 60.0F, 1.0F / 60.0F, &ThreadPool::Instance());
  }
  Check(!world.IsAlive(h), "Destroyed entity emitter stops and auto-reclaims once particles expire");

  // Kill() immediately removes live particles and reclaims slot
  SpawnParams sp{};
  sp.x = 50.0F;
  sp.y = 50.0F;
  const ParticleHandle kh = world.Spawn(fx, sp);
  StepWithClocks(world, 0.05F, 0.05F, nullptr);
  Check(world.ActiveParticleCount() > 0U, "Spawned emitter has active particles before Kill");
  world.Kill(kh);
  Check(!world.IsAlive(kh) && world.ActiveParticleCount() == 0U, "Kill immediately clears particles and reclaims slot");

  // Parallel vs serial determinism across 8 blocks (2,048 particles)
  EmitterLayerDef parLayer = EmitterLayerDef::MakeDefault();
  parLayer.burstCount = 2048U;
  parLayer.lifetime = {1.0F, 1.0F};
  parLayer.speed = {40.0F, 120.0F};
  parLayer.gravityY = 60.0F;
  parLayer.drag = 0.8F;

  ParticleWorld wSerial(16U, 4U);
  ParticleWorld wParallel(16U, 4U);
  wSerial.SetSeed(777U);
  wParallel.SetSeed(777U);
  const EffectId fxS = wSerial.Effects().UpsertEffect("par", MakeSingleLayerEffect(parLayer));
  const EffectId fxP = wParallel.Effects().UpsertEffect("par", MakeSingleLayerEffect(parLayer));

  BurstParams bp{};
  bp.x = 300.0F;
  bp.y = 300.0F;
  static_cast<void>(wSerial.Burst(fxS, bp));
  static_cast<void>(wParallel.Burst(fxP, bp));

  ThreadPool::SetForceSerial(true);
  StepWithClocks(wSerial, 0.05F, 0.05F, &ThreadPool::Instance());
  ThreadPool::SetForceSerial(false);
  StepWithClocks(wParallel, 0.05F, 0.05F, &ThreadPool::Instance());

  CheckEq(wSerial.ActiveParticleCount(), wParallel.ActiveParticleCount(),
          "Parallel and serial block stepping retain identical active particle counts");
  Check(NearlyEqual(wSerial.Blocks2D()[wSerial.ActiveBlocks()[0]].x[10],
                    wParallel.Blocks2D()[wParallel.ActiveBlocks()[0]].x[10], 1e-5F),
        "Parallel and serial block stepping produce identical particle positions");
  registry.ValidateInvariants();
}

void TestReviewHardeningAndEnumCoverage() {
  // 1. Enum ToString / FromString round-trips (ParticleTypes.h + BlendMode.h)
  Check(octarine::particles::EmitterClockFromString(ToString(EmitterClock::Sim)) == EmitterClock::Sim,
        "EmitterClock Sim round-trip");
  Check(octarine::particles::EmitterClockFromString(ToString(EmitterClock::Unscaled)) == EmitterClock::Unscaled,
        "EmitterClock Unscaled round-trip");
  Check(octarine::particles::EmitterClockFromString("bogus", EmitterClock::Unscaled) == EmitterClock::Unscaled,
        "EmitterClock fallback works");
  for (const EmitShapeType sh : {EmitShapeType::Point, EmitShapeType::Circle, EmitShapeType::Ring, EmitShapeType::Box,
                                 EmitShapeType::Line, EmitShapeType::Cone}) {
    Check(octarine::particles::EmitShapeTypeFromString(ToString(sh)) == sh, "EmitShapeType round-trip");
  }
  Check(octarine::particles::EmitShapeTypeFromString("bogus", EmitShapeType::Ring) == EmitShapeType::Ring,
        "EmitShapeType fallback works");
  for (const ParticleRenderMode rm : {ParticleRenderMode::Quad, ParticleRenderMode::Sprite,
                                      ParticleRenderMode::Stretched, ParticleRenderMode::Ring}) {
    Check(octarine::particles::ParticleRenderModeFromString(ToString(rm)) == rm, "ParticleRenderMode round-trip");
  }
  Check(
      octarine::particles::ParticleRenderModeFromString("bogus", ParticleRenderMode::Ring) == ParticleRenderMode::Ring,
      "ParticleRenderMode fallback works");
  Check(octarine::particles::VertexColorModeFromString(ToString(VertexColorMode::Rgba)) == VertexColorMode::Rgba,
        "VertexColorMode Rgba round-trip");
  Check(octarine::particles::VertexColorModeFromString(ToString(VertexColorMode::ShaderData)) ==
            VertexColorMode::ShaderData,
        "VertexColorMode ShaderData round-trip");
  Check(octarine::particles::VertexColorModeFromString("bogus", VertexColorMode::ShaderData) ==
            VertexColorMode::ShaderData,
        "VertexColorMode fallback works");
  Check(octarine::particles::CurveInterpFromString(ToString(CurveInterp::Linear)) == CurveInterp::Linear,
        "CurveInterp Linear round-trip");
  Check(octarine::particles::CurveInterpFromString(ToString(CurveInterp::Step)) == CurveInterp::Step,
        "CurveInterp Step round-trip");
  Check(octarine::particles::CurveInterpFromString("bogus", CurveInterp::Step) == CurveInterp::Step,
        "CurveInterp fallback works");
  Check(octarine::ToSdlBlendMode(BlendMode::BlendPremultiplied) != SDL_BLENDMODE_INVALID,
        "BlendMode::BlendPremultiplied maps to a valid SDL blend mode");

  // 2. LUT NaN safety, unsorted keyframes, empty curve reset, reversible solo/mute
  ParticleWorld world(16U, 4U);
  BakedFloatLut fl{};
  fl.FillConstant(2.5F);
  const float nanVal = std::numeric_limits<float>::quiet_NaN();
  Check(NearlyEqual(fl.Sample(nanVal), 2.5F), "BakedFloatLut::Sample(NaN) safely maps to sample[0]");
  BakedColorLut cl{};
  cl.FillConstant(SDL_FColor{0.2F, 0.4F, 0.6F, 0.8F});
  const SDL_FColor cNan = cl.Sample(nanVal);
  Check(NearlyEqual(cNan.r, 0.2F) && NearlyEqual(cNan.a, 0.8F), "BakedColorLut::Sample(NaN) safely maps to sample[0]");

  ParticleEffectDef def = ParticleEffectDef::MakeDefault();
  def.layerCount = 2U;
  def.layers[0].burstCount = 5U;
  def.layers[1].burstCount = 5U;
  EffectAuthoringData auth{};
  auth.layers.resize(2U);
  // Unsorted keyframes (t=1.0 before t=0.0)
  auth.layers[0].sizeCurve = {{1.0F, 3.0F}, {0.0F, 1.0F}};
  auth.layers[0].colorGradient = {{1.0F, SDL_FColor{0.0F, 0.0F, 0.0F, 0.0F}},
                                  {0.0F, SDL_FColor{1.0F, 1.0F, 1.0F, 1.0F}}};
  auth.layers[0].mute = true;
  const EffectId fx = world.Effects().UpsertEffect("lut_hardening", def, auth);
  const auto* eff = world.Effects().GetEffect(fx);
  Check(eff != nullptr && NearlyEqual(eff->layers[0].sizeLut.Sample(0.0F), 1.0F) &&
            NearlyEqual(eff->layers[0].sizeLut.Sample(1.0F), 3.0F),
        "Unsorted keyframes sort before baking");
  Check(eff->layers[0].enabled && !eff->layers[0].IsActive(),
        "Mute disables effective activity without clobbering enabled");
  // Unmute and clear curve -> must revert to active and identity LUT 1.0F
  auto* authMut = world.Effects().GetAuthoringMutable(fx);
  authMut->layers[0].mute = false;
  authMut->layers[0].sizeCurve.clear();
  world.Effects().BakeLuts(fx);
  Check(eff->layers[0].IsActive() && NearlyEqual(eff->layers[0].sizeLut.Sample(0.5F), 1.0F),
        "Clearing curve resets LUT to identity and unmuting restores activity");

  // 3. Additive 2.5D shadows emit in separate untextured Blend pass before body
  Registry reg;
  SetupCameraAndConfig(reg);
  RenderQueue rq(256U);
  EmitterLayerDef addSh = EmitterLayerDef::MakeDefault();
  addSh.burstCount = 2U;
  addSh.lifetime = {2.0F, 2.0F};
  addSh.hasHeight = true;
  addSh.drawShadow = true;
  addSh.blendMode = BlendMode::Add;
  addSh.initialZ = {12.0F, 12.0F};
  addSh.size = {8.0F, 8.0F};
  const EffectId addShFx = world.Effects().UpsertEffect("add_shadow", MakeSingleLayerEffect(addSh));
  BurstParams bp{};
  bp.x = 300.0F;
  bp.y = 300.0F;
  static_cast<void>(world.Burst(addShFx, bp));
  RenderParticleWorld(world, reg, rq, false);
  CheckEq(rq.Size(), static_cast<std::size_t>(2U), "Additive 2.5D shadows split into shadow Blend + body Add batches");
  auto it = rq.begin();
  Check(it->payload.particleBatch.blendMode == SDL_BLENDMODE_BLEND, "Shadow batch uses standard alpha blend");
  ++it;
  Check(it->payload.particleBatch.blendMode == SDL_BLENDMODE_ADD, "Body batch retains additive blend");

  // 4. Y-sort cross-band burst separation & extreme depth safety
  world.ClearActive();
  rq.Clear();
  rq.SetLayerYSort(5U, true, 16.0F);
  EmitterLayerDef yLayer = EmitterLayerDef::MakeDefault();
  yLayer.burstCount = 2U;
  yLayer.lifetime = {1.0F, 1.0F};
  yLayer.layer = 5;
  const EffectId yFx = world.Effects().UpsertEffect("ysort_fx", MakeSingleLayerEffect(yLayer));
  bp.y = 50.0F;
  static_cast<void>(world.Burst(yFx, bp));
  bp.y = 600.0F;
  static_cast<void>(world.Burst(yFx, bp));
  CheckEq(world.ActiveBlockCount(), 2U, "Bursts at distant Y anchors do not coalesce into one block");
  RenderParticleWorld(world, reg, rq, false);
  CheckEq(rq.Size(), static_cast<std::size_t>(2U), "Distant Y-sorted bursts emit separate depth-band batches");

  // 5. Attachment lifecycle: manual Pause preserved, StopOnDestroy kills immediately, component removal stops
  world.ClearActive();
  EmitterLayerDef cont = EmitterLayerDef::MakeDefault();
  cont.emissionRate = 120.0F;
  cont.lifetime = {1.0F, 1.0F};
  const EffectId contFx = world.Effects().UpsertEffect("att_life", MakeSingleLayerEffect(cont));
  const Entity e1 = reg.CreateEntity();
  reg.AddComponent(e1, PositionComponent{glm::vec2(100.0F, 100.0F)});
  const ParticleHandle h1 = world.Attach(reg, e1, contFx);
  ContextFacade ctx(&reg, 1.0F / 60.0F, nullptr, nullptr);
  world.Pause(h1);
  StepParticleWorld(world, reg, nullptr, nullptr, ctx);
  CheckEq(world.ActiveParticleCount(), 0U, "SyncAttachments does not clobber manual Pause(handle)");
  world.Resume(h1);
  StepParticleWorld(world, reg, nullptr, nullptr, ctx);
  Check(world.ActiveParticleCount() > 0U, "Resume restores emission on attached emitter");

  // Remove component from live entity -> stops emitter
  reg.RemoveComponent<ParticleEmitterAttachment>(e1);
  StepParticleWorld(world, reg, nullptr, nullptr, ctx);
  const std::uint32_t countAfterRemove = world.ActiveParticleCount();
  StepParticleWorld(world, reg, nullptr, nullptr, ctx);
  Check(world.ActiveParticleCount() <= countAfterRemove, "Removing ParticleEmitterAttachment stops emission");

  // StopOnDestroy == true -> Kill immediately on BlamEntity
  const Entity e2 = reg.CreateEntity();
  reg.AddComponent(e2, PositionComponent{glm::vec2(200.0F, 200.0F)});
  const ParticleHandle h2 = world.Attach(reg, e2, contFx);
  reg.GetComponent<ParticleEmitterAttachment>(e2).SetStopOnDestroy(true);
  StepParticleWorld(world, reg, nullptr, nullptr, ctx);
  Check(world.IsAlive(h2), "Second attached emitter is alive");
  reg.BlamEntity(e2);
  StepParticleWorld(world, reg, nullptr, nullptr, ctx);
  Check(!world.IsAlive(h2), "StopOnDestroy=true immediately kills emitter on entity destruction");

  // 6. SetMaxActive preserves generations (no ABA aliasing) and defers scratch resize safely
  world.ClearActive();
  const ParticleHandle oldHandle = world.Spawn(contFx, SpawnParams{});
  const std::uint32_t oldGen = oldHandle.Generation();
  const SDL_Vertex* scratchBefore = world.VertexScratch().data();
  world.SetMaxActive(400U * ParticleWorld::kBlockSize);
  Check(!world.IsAlive(oldHandle), "Old handle invalid after SetMaxActive reallocation");
  const ParticleHandle newHandle = world.Spawn(contFx, SpawnParams{});
  Check(newHandle.Generation() != oldGen || newHandle.SlotIndex() != oldHandle.SlotIndex(),
        "SetMaxActive increments generations to prevent ABA aliasing");
  CheckEq(world.VertexScratch().data(), scratchBefore,
          "SetMaxActive defers vertexScratch_ reallocation until RenderParticleWorld");
  rq.Clear();
  RenderParticleWorld(world, reg, rq, false);
  Check(world.MaxVertexQuads() >= 400U * ParticleWorld::kBlockSize,
        "RenderParticleWorld grows vertexScratch_ safely at frame boundary");
  reg.ValidateInvariants();
}

void TestDelayedBurstQueueForStartDelay() {
  ParticleWorld world(32U, 4U);
  world.SetSeed(555U);

  // 1. Multi-layer one-shot Burst(): layer 0 fires immediately, layer 1 queues with startDelay
  ParticleEffectDef def = ParticleEffectDef::MakeDefault();
  def.layerCount = 2U;
  def.clock = EmitterClock::Sim;
  def.layers[0].burstCount = 3U;
  def.layers[0].startDelay = 0.0F;
  def.layers[0].lifetime = {1.0F, 1.0F};
  def.layers[1].burstCount = 5U;
  def.layers[1].startDelay = 0.15F;
  def.layers[1].lifetime = {1.0F, 1.0F};
  const EffectId fx = world.Effects().UpsertEffect("delayed_multi", def);

  BurstParams bp{};
  bp.x = 200.0F;
  bp.y = 300.0F;
  const std::uint32_t immediate = world.Burst(fx, bp);
  CheckEq(immediate, 3U, "Burst immediately emits layer with startDelay == 0");
  CheckEq(world.ActiveParticleCount(), 3U, "Only non-delayed layer spawns immediately");
  CheckEq(world.PendingDelayedBurstCount(), 1U, "Delayed layer is queued in DelayedBurst buffer");

  StepWithClocks(world, 0.10F, 0.10F, nullptr);
  CheckEq(world.ActiveParticleCount(), 3U, "Delayed layer does not fire before startDelay elapses");
  CheckEq(world.PendingDelayedBurstCount(), 1U, "Delayed entry remains pending mid-delay");

  StepWithClocks(world, 0.06F, 0.06F, nullptr);
  CheckEq(world.ActiveParticleCount(), 8U, "Delayed layer fires once delayRemaining <= 0");
  CheckEq(world.PendingDelayedBurstCount(), 0U, "Fired delayed entry is removed from queue");

  // 2. EnqueueBurst honors startDelay and preserves deterministic FIFO order
  world.ClearActive();
  EmitterLayerDef delayedOnly = EmitterLayerDef::MakeDefault();
  delayedOnly.burstCount = 1U;
  delayedOnly.startDelay = 0.10F;
  delayedOnly.lifetime = {1.0F, 1.0F};
  delayedOnly.speed = {0.0F, 0.0F};
  const EffectId delayFx = world.Effects().UpsertEffect("delay_fifo", MakeSingleLayerEffect(delayedOnly));

  BurstParams bpA{};
  bpA.x = 100.0F;
  bpA.y = 100.0F;
  BurstParams bpB{};
  bpB.x = 250.0F;
  bpB.y = 100.0F;
  world.EnqueueBurst(delayFx, bpA);
  world.EnqueueBurst(delayFx, bpB);
  StepWithClocks(world, 0.04F, 0.04F, nullptr);
  CheckEq(world.ActiveParticleCount(), 0U, "EnqueueBurst queues delayed layers instead of firing immediately");
  CheckEq(world.PendingDelayedBurstCount(), 2U, "Both EnqueueBurst calls are pending in DelayedBurst queue");

  StepWithClocks(world, 0.08F, 0.08F, nullptr);
  CheckEq(world.ActiveParticleCount(), 2U, "Both delayed EnqueueBurst entries fire after startDelay");
  const std::uint16_t blkIdx = world.ActiveBlocks()[0];
  Check(NearlyEqual(world.Blocks2D()[blkIdx].x[0], 100.0F) && NearlyEqual(world.Blocks2D()[blkIdx].x[1], 250.0F),
        "DelayedBurst queue preserves deterministic FIFO firing order");

  // 3. Sim vs Unscaled clock isolation (hitstop / pause freezes Sim delayed bursts, ticks Unscaled)
  world.ClearActive();
  const EffectId simFx =
      world.Effects().UpsertEffect("delay_sim", MakeSingleLayerEffect(delayedOnly, EmitterClock::Sim));
  const EffectId unscaledFx =
      world.Effects().UpsertEffect("delay_unscaled", MakeSingleLayerEffect(delayedOnly, EmitterClock::Unscaled));
  static_cast<void>(world.Burst(simFx, bpA));
  static_cast<void>(world.Burst(unscaledFx, bpB));
  CheckEq(world.PendingDelayedBurstCount(), 2U, "Both Sim and Unscaled delayed bursts queued");

  StepWithClocks(world, 0.0F, 0.12F, nullptr);
  CheckEq(world.ActiveParticleCount(), 1U, "Unscaled delayed burst fires while Sim clock is paused");
  CheckEq(world.PendingDelayedBurstCount(), 1U, "Sim delayed burst stays pending while Sim clock is paused");

  StepWithClocks(world, 0.12F, 0.0F, nullptr);
  CheckEq(world.ActiveParticleCount(), 2U, "Sim delayed burst fires once Sim clock resumes");
  CheckEq(world.PendingDelayedBurstCount(), 0U, "All delayed bursts drained");

  // 4. BurstFromHandle honors startDelay and drops cleanly if killed before firing
  world.ClearActive();
  SpawnParams sp{};
  sp.x = 320.0F;
  sp.y = 240.0F;
  sp.autoBurst = true;
  const ParticleHandle liveH = world.Spawn(delayFx, sp);
  CheckEq(world.ActiveParticleCount(), 0U, "Spawn autoBurst queues delayed layer via BurstFromHandle");
  CheckEq(world.PendingDelayedBurstCount(), 1U, "BurstFromHandle enqueues delayed entry");
  StepWithClocks(world, 0.12F, 0.12F, nullptr);
  CheckEq(world.ActiveParticleCount(), 1U, "BurstFromHandle delayed layer fires after startDelay");
  world.Kill(liveH);

  const ParticleHandle killedH = world.Spawn(delayFx, sp);
  CheckEq(world.PendingDelayedBurstCount(), 1U, "Second emitter delayed burst queued");
  world.Kill(killedH);
  StepWithClocks(world, 0.15F, 0.15F, nullptr);
  CheckEq(world.ActiveParticleCount(), 0U, "Killed emitter skips pending delayed burst cleanly");

  // 5. ClearActive empties delayed burst queue; overflow drops cleanly without crash
  world.ClearActive();
  static_cast<void>(world.Burst(delayFx, bpA));
  CheckEq(world.PendingDelayedBurstCount(), 1U, "Delayed burst queued before ClearActive");
  world.ClearActive();
  CheckEq(world.PendingDelayedBurstCount(), 0U, "ClearActive clears pending delayed burst queue");
  StepWithClocks(world, 0.20F, 0.20F, nullptr);
  CheckEq(world.ActiveParticleCount(), 0U, "Cleared delayed bursts do not fire on later steps");

  world.ResetTelemetryCounters();
  for (std::uint32_t i = 0U; i < ParticleWorld::kMaxDelayedBursts + 20U; ++i) {
    static_cast<void>(world.Burst(delayFx, bpA));
  }
  CheckEq(world.PendingDelayedBurstCount(), ParticleWorld::kMaxDelayedBursts,
          "DelayedBurst queue caps cleanly at fixed capacity");
  CheckEq(world.DroppedBursts(), 20U, "DelayedBurst overflow increments DroppedBursts cleanly");
}

void TestDelayedBurstSkipsMutedLayerOnHotReload() {
  ParticleWorld world(16U, 4U);
  world.SetSeed(53U);

  EmitterLayerDef delayed = EmitterLayerDef::MakeDefault();
  delayed.burstCount = 2U;
  delayed.startDelay = 0.10F;
  delayed.lifetime = {1.0F, 1.0F};
  const EffectId fx = world.Effects().UpsertEffect("delay_mute", MakeSingleLayerEffect(delayed));

  BurstParams bp{};
  bp.x = 100.0F;
  bp.y = 100.0F;
  static_cast<void>(world.Burst(fx, bp));

  SpawnParams sp{};
  sp.x = 120.0F;
  sp.y = 120.0F;
  sp.autoBurst = true;
  const ParticleHandle h = world.Spawn(fx, sp);
  CheckEq(world.PendingDelayedBurstCount(), 2U, "One-shot and emitter delayed bursts queued before hot reload");

  // Hot-reload effect with layer disabled before startDelay elapses
  EmitterLayerDef disabled = delayed;
  disabled.enabled = false;
  static_cast<void>(world.Effects().UpsertEffect("delay_mute", MakeSingleLayerEffect(disabled)));

  StepWithClocks(world, 0.15F, 0.15F, nullptr);
  CheckEq(world.ActiveParticleCount(), 0U, "Delayed bursts skip layers disabled via hot reload before firing");
  CheckEq(world.PendingDelayedBurstCount(), 0U, "Skipped disabled delayed bursts drain from queue");
  world.Kill(h);
}

void TestHollowRingGeometryOnStandardRenderer() {
  Registry registry;
  SetupCameraAndConfig(registry);
  RenderQueue rq(256U);
  rq.SetLayerYSort(5U, false);

  ParticleWorld world(16U, 4U);
  world.SetSeed(17U);

  // 1. Untextured ring with materialId == 0 emits 16 trapezoidal quads (64 verts, 96 indices)
  //    With snapToPixel=true, center and all outer/inner ring vertices snap to integer pixels with shared seams.
  EmitterLayerDef ring = EmitterLayerDef::MakeDefault();
  ring.layer = 5;
  ring.renderMode = ParticleRenderMode::Ring;
  ring.materialId = 0U;
  ring.lifetime = {1.0F, 1.0F};
  ring.size = {40.0F, 40.0F};  // outer radius = 20.0F, inner radius = 20.0F * 0.80F = 16.0F
  ring.colorLut.FillConstant(SDL_FColor{0.3F, 0.6F, 0.9F, 0.75F});
  ring.snapToPixel = true;
  const EffectId ringFx = world.Effects().UpsertEffect("hollow_ring", MakeSingleLayerEffect(ring));

  BurstParams bp{};
  bp.x = 400.3F;  // snaps to 400.0F
  bp.y = 300.7F;  // snaps to 301.0F
  bp.explicitCount = 1U;
  static_cast<void>(world.Burst(ringFx, bp));

  RenderParticleWorld(world, registry, rq, /*rendererIsGpu=*/false);
  CheckEq(rq.Size(), static_cast<std::size_t>(1U), "Hollow ring submits a single PARTICLE_BATCH");
  const auto& cmd = rq.begin()->payload.particleBatch;
  CheckEq(cmd.vertexCount, 64, "Untextured standard Ring emits 16 quad segments (64 vertices)");
  CheckEq(cmd.indexCount, 96, "Untextured standard Ring emits 16 quad segments (96 indices)");

  bool radiiValid = true;
  bool colorsValid = true;
  bool allIntCoords = true;
  bool seamsWatertight = true;
  for (std::size_t q = 0U; q < 16U; ++q) {
    const SDL_Vertex* qv = cmd.vertices + (q * 4U);
    const SDL_Vertex* nextQv = cmd.vertices + (((q + 1U) % 16U) * 4U);
    const float r0 = std::hypot(qv[0].position.x - 400.0F, qv[0].position.y - 301.0F);
    const float r1 = std::hypot(qv[1].position.x - 400.0F, qv[1].position.y - 301.0F);
    const float r2 = std::hypot(qv[2].position.x - 400.0F, qv[2].position.y - 301.0F);
    const float r3 = std::hypot(qv[3].position.x - 400.0F, qv[3].position.y - 301.0F);
    if (!NearlyEqual(r0, 16.0F, 0.85F) || !NearlyEqual(r3, 16.0F, 0.85F) || !NearlyEqual(r1, 20.0F, 0.85F) ||
        !NearlyEqual(r2, 20.0F, 0.85F)) {
      radiiValid = false;
    }
    if (qv[2].position.x != nextQv[1].position.x || qv[2].position.y != nextQv[1].position.y ||
        qv[3].position.x != nextQv[0].position.x || qv[3].position.y != nextQv[0].position.y) {
      seamsWatertight = false;
    }
    for (int v = 0; v < 4; ++v) {
      if (std::floor(qv[v].position.x) != qv[v].position.x || std::floor(qv[v].position.y) != qv[v].position.y) {
        allIntCoords = false;
      }
      if (!NearlyEqual(qv[v].color.r, 0.3F, 1e-3F) || !NearlyEqual(qv[v].color.a, 0.75F, 1e-3F)) {
        colorsValid = false;
      }
    }
  }
  Check(radiiValid,
        "Hollow ring vertices form crisp concentric inner (0.80*R) and outer (R) perimeter around snapped center");
  Check(allIntCoords, "Hollow ring with snap_to_pixel snaps every vertex to integer pixel coordinates");
  Check(seamsWatertight, "Snapped hollow ring segments share exact seam vertices with zero gaps");
  Check(colorsValid, "Hollow ring vertices preserve particle color and alpha");

  // 1b. Small ring preserves minimum rim thickness (>= 1.75px) instead of collapsing to subpixel hairline
  world.ClearActive();
  rq.Clear();
  EmitterLayerDef smallRing = ring;
  smallRing.snapToPixel = false;
  smallRing.size = {10.0F, 10.0F};  // halfW = 5.0F -> min(5*0.80=4.0, 5-1.75=3.25) -> innerR = 3.25F
  const EffectId smallFx = world.Effects().UpsertEffect("small_ring", MakeSingleLayerEffect(smallRing));
  bp.x = 400.0F;
  bp.y = 300.0F;
  static_cast<void>(world.Burst(smallFx, bp));
  RenderParticleWorld(world, registry, rq, false);
  const auto& smallCmd = rq.begin()->payload.particleBatch;
  const float smallInnerR =
      std::hypot(smallCmd.vertices[0].position.x - 400.0F, smallCmd.vertices[0].position.y - 300.0F);
  const float smallOuterR =
      std::hypot(smallCmd.vertices[1].position.x - 400.0F, smallCmd.vertices[1].position.y - 300.0F);
  Check(NearlyEqual(smallOuterR, 5.0F, 0.05F) && NearlyEqual(smallOuterR - smallInnerR, 1.75F, 0.05F),
        "Small hollow ring clamps rim thickness to >= 1.75px");

  // 2. Elliptical ring respects particle rotation (90 deg swaps X/Y extents)
  world.ClearActive();
  rq.Clear();
  EmitterLayerDef rotRing = ring;
  rotRing.aspectRatio = 0.5F;  // unrotated: rx=20, ry=10; rotated 90 deg: rx=10, ry=20
  rotRing.snapToPixel = false;
  rotRing.initialRot = {1.5707963F, 1.5707963F};
  const EffectId rotFx = world.Effects().UpsertEffect("rot_ring", MakeSingleLayerEffect(rotRing));
  bp.x = 500.0F;
  bp.y = 300.0F;
  static_cast<void>(world.Burst(rotFx, bp));
  RenderParticleWorld(world, registry, rq, false);
  const auto& rotCmd = rq.begin()->payload.particleBatch;
  float maxDx = 0.0F;
  float maxDy = 0.0F;
  for (int v = 0; v < rotCmd.vertexCount; ++v) {
    maxDx = std::max(maxDx, std::abs(rotCmd.vertices[v].position.x - 500.0F));
    maxDy = std::max(maxDy, std::abs(rotCmd.vertices[v].position.y - 300.0F));
  }
  Check(NearlyEqual(maxDx, 10.0F, 0.1F) && NearlyEqual(maxDy, 20.0F, 0.1F),
        "Hollow ring geometry respects particle rotation and aspectRatio");

  registry.ValidateInvariants();
}

void TestHollowRingMaterialFallbackAndOverflow() {
  Registry registry;
  SetupCameraAndConfig(registry);
  RenderQueue rq(256U);
  rq.SetLayerYSort(5U, false);

  ParticleWorld world(16U, 4U);
  world.SetSeed(19U);

  EmitterLayerDef ring = EmitterLayerDef::MakeDefault();
  ring.layer = 5;
  ring.renderMode = ParticleRenderMode::Ring;
  ring.materialId = 0U;
  ring.lifetime = {1.0F, 1.0F};
  ring.size = {40.0F, 40.0F};
  const EffectId ringFx = world.Effects().UpsertEffect("hollow_ring_overflow", MakeSingleLayerEffect(ring));

  BurstParams bp{};
  bp.x = 400.0F;
  bp.y = 300.0F;
  bp.explicitCount = 1U;

  // 1. Ring with materialId != 0 keeps single quad (4 vertices)
  EmitterLayerDef matRing = ring;
  matRing.materialId = 2U;
  const EffectId matFx = world.Effects().UpsertEffect("mat_ring", MakeSingleLayerEffect(matRing));
  static_cast<void>(world.Burst(matFx, bp));
  RenderParticleWorld(world, registry, rq, false);
  CheckEq(rq.begin()->payload.particleBatch.vertexCount, 4, "Ring with materialId != 0 still emits a single quad");

  // 2. Vertex scratch overflow drops hollow ring cleanly without reallocating
  world.ClearActive();
  world.ResetTelemetryCounters();
  world.SetVertexScratchMaxQuadsForTest(10U);  // < 16 quads required by 1 hollow ring
  const SDL_Vertex* scratchPtr = world.VertexScratch().data();
  static_cast<void>(world.Burst(ringFx, bp));
  rq.Clear();
  RenderParticleWorld(world, registry, rq, false);
  CheckEq(world.VertexScratch().data(), scratchPtr, "Hollow ring cap overflow never reallocates vertex scratch");
  CheckEq(rq.Size(), static_cast<std::size_t>(0U), "Hollow ring does not emit partial geometry on cap overflow");
  Check(world.DroppedQuads() >= 16U, "Hollow ring cap overflow increments DroppedQuads");

  registry.ValidateInvariants();
}

void TestHeight25DShadowLayerAndVisibilityCulling() {
  Registry registry;
  SetupCameraAndConfig(registry);
  RenderQueue rq(256U);

  ParticleWorld world(16U, 8U);
  world.SetSeed(29U);

  EmitterLayerDef layer = EmitterLayerDef::MakeDefault();
  CheckEq(layer.shadowLayer, -1, "EmitterLayerDef::shadowLayer defaults to -1");
  layer.layer = 6;
  layer.burstCount = 2U;
  layer.lifetime = {1.0F, 1.0F};
  layer.size = {12.0F, 12.0F};
  layer.hasHeight = true;
  layer.drawShadow = true;
  layer.shadowLayer = 2;
  layer.initialZ = {16.0F, 16.0F};
  const EffectId fx = world.Effects().UpsertEffect("cross_shadow", MakeSingleLayerEffect(layer));

  BurstParams bp{};
  bp.x = 400.0F;
  bp.y = 300.0F;
  static_cast<void>(world.Burst(fx, bp));

  RenderParticleWorld(world, registry, rq, false);
  rq.Sort();
  CheckEq(rq.Size(), static_cast<std::size_t>(2U), "shadow_layer != layer splits shadow and body into 2 batches");
  auto it = rq.begin();
  const auto shadowBatchLayer = static_cast<std::uint32_t>((it->sortKey >> 48U) & 0xFFFFU);
  CheckEq(shadowBatchLayer, 2U, "Shadow batch renders on height_2_5d.shadow_layer");
  CheckEq(it->payload.particleBatch.vertexCount, 8, "Shadow batch contains 2 shadow quads");
  Check(it->payload.particleBatch.blendMode == SDL_BLENDMODE_BLEND && it->payload.particleBatch.texture == nullptr &&
            it->materialId == 0U,
        "Shadow batch uses untextured Blend pass with materialId 0");
  ++it;
  const auto bodyBatchLayer = static_cast<std::uint32_t>((it->sortKey >> 48U) & 0xFFFFU);
  CheckEq(bodyBatchLayer, 6U, "Body batch remains on layer 6");
  CheckEq(it->payload.particleBatch.vertexCount, 8, "Body batch contains 2 body quads");

  // Visibility predicate receives shadowLayer (2) for shadows and body layer (6) for bodies
  struct LayerFilter {
    int blockedLayer = -1;
    bool sawShadowLayer = false;
    bool sawBodyLayer = false;
  };
  LayerFilter filter{};
  filter.blockedLayer = 2;
  world.SetVisibilityPredicate(
      [](void* ud, float, float, const int visLayer) noexcept {
        auto* f = static_cast<LayerFilter*>(ud);
        if (visLayer == 2) f->sawShadowLayer = true;
        if (visLayer == 6) f->sawBodyLayer = true;
        return visLayer != f->blockedLayer;
      },
      &filter);

  rq.Clear();
  RenderParticleWorld(world, registry, rq, false);
  Check(filter.sawShadowLayer && filter.sawBodyLayer,
        "Visibility predicate is queried with shadowLayer for shadows and renderLayer for bodies");
  CheckEq(rq.Size(), static_cast<std::size_t>(1U), "Hiding shadowLayer culls shadows while keeping body batch");
  CheckEq(static_cast<std::uint32_t>((rq.begin()->sortKey >> 48U) & 0xFFFFU), 6U,
          "Remaining batch when shadowLayer is culled is body layer 6");

  filter.blockedLayer = 6;
  rq.Clear();
  RenderParticleWorld(world, registry, rq, false);
  CheckEq(rq.Size(), static_cast<std::size_t>(1U), "Hiding body layer culls body while keeping shadow batch");
  CheckEq(static_cast<std::uint32_t>((rq.begin()->sortKey >> 48U) & 0xFFFFU), 2U,
          "Remaining batch when body layer is culled is shadowLayer 2");

  // shadowLayer == renderLayer keeps inline shadow rendering in a single batch
  world.SetVisibilityPredicate(nullptr, nullptr);
  world.ClearActive();
  rq.Clear();
  EmitterLayerDef sameLayer = layer;
  sameLayer.shadowLayer = 6;
  const EffectId sameFx = world.Effects().UpsertEffect("same_shadow", MakeSingleLayerEffect(sameLayer));
  static_cast<void>(world.Burst(sameFx, bp));
  RenderParticleWorld(world, registry, rq, false);
  CheckEq(rq.Size(), static_cast<std::size_t>(1U), "shadow_layer == layer renders shadows inline in a single batch");
  CheckEq(rq.begin()->payload.particleBatch.vertexCount, 16,
          "Inline same-layer batch contains both 2 shadow quads and 2 body quads");

  registry.ValidateInvariants();
}

void TestBurstParamsSpeedScale() {
  ParticleWorld world(16U, 4U);
  world.SetSeed(71U);

  EmitterLayerDef layer = EmitterLayerDef::MakeDefault();
  layer.burstCount = 1U;
  layer.lifetime = {1.0F, 1.0F};
  layer.speed = {100.0F, 100.0F};
  layer.angleRad = {0.0F, 0.0F};
  layer.size = {10.0F, 10.0F};
  layer.hasHeight = true;
  layer.initialZ = {8.0F, 8.0F};
  layer.initialVz = {40.0F, 40.0F};
  const EffectId fx = world.Effects().UpsertEffect("spd_fx", MakeSingleLayerEffect(layer));

  BurstParams defaultBp{};
  Check(NearlyEqual(defaultBp.speedScale, 1.0F), "BurstParams::speedScale defaults to 1.0f");

  // 1. speedScale = 2.5 with scale = 1.0 multiplies initial velocity without scaling size or initialZ
  BurstParams bp1{};
  bp1.x = 100.0F;
  bp1.y = 200.0F;
  bp1.scale = 1.0F;
  bp1.speedScale = 2.5F;
  static_cast<void>(world.Burst(fx, bp1));

  // 2. Second burst with same scale/pos/tint but different speedScale coalesces into the same block
  BurstParams bp2 = bp1;
  bp2.speedScale = 0.5F;
  static_cast<void>(world.Burst(fx, bp2));

  CheckEq(world.ActiveBlockCount(), 1U, "Bursts with differing speedScale coalesce cleanly when block keys match");
  const std::uint16_t b0 = world.ActiveBlocks()[0];
  Check(NearlyEqual(world.Headers()[b0].scale, 1.0F), "speedScale leaves BlockHeader::scale (particle size) unchanged");
  Check(NearlyEqual(world.Blocks2D()[b0].vx[0], 250.0F) && NearlyEqual(world.Blocks2D()[b0].vy[0], 0.0F),
        "speedScale=2.5 multiplies initial 2D speed independently of scale");
  Check(NearlyEqual(world.Blocks2D()[b0].vx[1], 50.0F),
        "Coalesced burst preserves per-particle initial speedScale=0.5");
  const std::uint16_t hb0 = world.Headers()[b0].heightBlockIdx;
  Check(NearlyEqual(world.BlocksHeight()[hb0].z[0], 8.0F) && NearlyEqual(world.BlocksHeight()[hb0].vz[0], 100.0F),
        "speedScale scales initialVz while leaving initialZ unchanged");

  // 3. Independent combination of scale = 2.0 and speedScale = 0.5 -> size scale 2.0, net speed 100
  world.ClearActive();
  BurstParams bp3{};
  bp3.x = 100.0F;
  bp3.y = 200.0F;
  bp3.scale = 2.0F;
  bp3.speedScale = 0.5F;
  static_cast<void>(world.Burst(fx, bp3));
  const std::uint16_t b1 = world.ActiveBlocks()[0];
  Check(NearlyEqual(world.Headers()[b1].scale, 2.0F) && NearlyEqual(world.Blocks2D()[b1].vx[0], 100.0F),
        "scale and speedScale compose independently (scale=2, speedScale=0.5 -> vx=100, hdr.scale=2)");

  // 4. Delayed burst preserves speedScale across startDelay
  world.ClearActive();
  EmitterLayerDef delayedSpd = layer;
  delayedSpd.startDelay = 0.08F;
  const EffectId delayedSpdFx = world.Effects().UpsertEffect("delayed_spd", MakeSingleLayerEffect(delayedSpd));
  BurstParams bpDelayed{};
  bpDelayed.x = 100.0F;
  bpDelayed.y = 200.0F;
  bpDelayed.speedScale = 3.0F;
  static_cast<void>(world.Burst(delayedSpdFx, bpDelayed));
  StepWithClocks(world, 0.10F, 0.10F, nullptr);
  CheckEq(world.ActiveParticleCount(), 1U, "Delayed burst with speedScale fires after delay");
  Check(NearlyEqual(world.Blocks2D()[world.ActiveBlocks()[0]].vx[0], 300.0F),
        "DelayedBurst preserves BurstParams::speedScale");

  // 5. Edge-case sanitization: 0 and negative clamp to 0.0F; NaN falls back to 1.0F
  world.ClearActive();
  BurstParams bpEdge{};
  bpEdge.x = 100.0F;
  bpEdge.y = 200.0F;
  bpEdge.speedScale = 0.0F;
  static_cast<void>(world.Burst(fx, bpEdge));
  bpEdge.speedScale = -2.0F;
  static_cast<void>(world.Burst(fx, bpEdge));
  bpEdge.speedScale = std::numeric_limits<float>::quiet_NaN();
  static_cast<void>(world.Burst(fx, bpEdge));
  const std::uint16_t bEdge = world.ActiveBlocks()[0];
  Check(NearlyEqual(world.Blocks2D()[bEdge].vx[0], 0.0F), "speedScale=0.0 zeroes initial velocity");
  Check(NearlyEqual(world.Blocks2D()[bEdge].vx[1], 0.0F), "Negative speedScale clamps to 0.0");
  Check(NearlyEqual(world.Blocks2D()[bEdge].vx[2], 100.0F), "NaN speedScale falls back to 1.0");
}

void TestLazyBlocksAndVertexScratchGrowth() {
  Registry registry;
  SetupCameraAndConfig(registry);
  RenderQueue rq(256U);
  rq.SetLayerYSort(5U, false);

  // 1. Default ParticleWorld starts with 0 vertexScratch_ bytes and 64 blocks2D_ blocks (0.56 MiB).
  ParticleWorld world;
  world.SetSeed(2026U);
  CheckEq(world.VertexScratch().size(), std::size_t{0U}, "ParticleWorld starts with 0 vertexScratch_ vertices");
  CheckEq(world.VertexScratch().capacity(), std::size_t{0U}, "ParticleWorld starts with 0 vertexScratch_ capacity");
  CheckEq(world.AllocatedVertexQuads(), 0U, "ParticleWorld starts with 0 allocated vertex quads");
  CheckEq(world.MaxVertexQuads(), ParticleWorld::kDefaultMaxQuads, "MaxVertexQuads reports 81,920 quad cap");
  CheckEq(world.Blocks2D().size(), std::size_t{ParticleWorld::kInitialBlockCount},
          "ParticleWorld starts with 64 blocks2D_ blocks");
  CheckEq(world.Blocks2D().capacity(), std::size_t{ParticleWorld::kInitialBlockCount},
          "ParticleWorld starts with exact 64-block capacity (0.56 MiB)");
  CheckEq(world.AllocatedBlockCount(), ParticleWorld::kInitialBlockCount, "AllocatedBlockCount starts at 64");
  CheckEq(world.Capacity(), ParticleWorld::kDefaultBlockCount * ParticleWorld::kBlockSize,
          "Logical Capacity remains 65,536 particles");

  const std::size_t bootMemBytes = world.GetEstimatedMemoryBytes();
  Check(bootMemBytes < std::size_t{2U} * std::size_t{1024U} * std::size_t{1024U},
        "Default ParticleWorld initial memory estimate is < 2 MiB (lazy vertexScratch + 64 blocks)");

  // 2. Rendering with 0 active blocks keeps vertexScratch_ at 0 bytes.
  RenderParticleWorld(world, registry, rq, false);
  CheckEq(world.VertexScratch().capacity(), std::size_t{0U},
          "RenderParticleWorld with 0 active particles does not allocate vertexScratch_");
  CheckEq(world.GetEstimatedMemoryBytes(), bootMemBytes, "Idle render leaves GetEstimatedMemoryBytes unchanged");

  // 3. Small burst (100 particles) keeps blocks2D_ at 64 and grows vertexScratch_ to 4,096 quads.
  EmitterLayerDef layer = EmitterLayerDef::MakeDefault();
  layer.layer = 5;
  layer.size = {6.0F, 6.0F};
  layer.lifetime = {2.0F, 2.0F};
  layer.speed = {20.0F, 40.0F};
  const EffectId fx = world.Effects().UpsertEffect("lazy_fx", MakeSingleLayerEffect(layer));

  BurstParams bp{};
  bp.x = 640.0F;
  bp.y = 360.0F;
  bp.explicitCount = 100U;
  CheckEq(world.Burst(fx, bp), 100U, "Small burst spawns 100 particles");
  CheckEq(world.AllocatedBlockCount(), 64U, "Small burst does not grow blocks2D_ past 64");

  const float savedX0 = world.Blocks2D()[0].x[0];
  const float savedY0 = world.Blocks2D()[0].y[0];
  const float savedVx0 = world.Blocks2D()[0].vx[0];

  RenderParticleWorld(world, registry, rq, false);
  CheckEq(world.AllocatedVertexQuads(), ParticleWorld::kVertexScratchQuadIncrement,
          "Small render grows vertexScratch_ by one 4,096-quad increment");
  CheckEq(world.VertexScratch().capacity(), std::size_t{ParticleWorld::kVertexScratchQuadIncrement} * 4U,
          "vertexScratch_ capacity matches exact 4,096-quad increment");
  const std::size_t afterSmallRenderBytes = world.GetEstimatedMemoryBytes();
  CheckEq(afterSmallRenderBytes, bootMemBytes + (std::size_t{4096U} * 4U * sizeof(SDL_Vertex)),
          "GetEstimatedMemoryBytes increases by exact 4,096-quad vertexScratch_ bytes");

  // 4. Burst past 16,384 particles (total 20,000) grows blocks2D_ cleanly (64 -> 128) preserving existing data.
  bp.explicitCount = 19900U;
  CheckEq(world.Burst(fx, bp), 19900U, "Large burst emits 19,900 additional particles past 16,384 boundary");
  CheckEq(world.ActiveParticleCount(), 20000U, "ActiveParticleCount reaches 20,000");
  CheckEq(world.ActiveBlockCount(), 79U, "20,000 particles occupy 79 blocks");
  CheckEq(world.AllocatedBlockCount(), 128U, "blocks2D_ grows cleanly from 64 to 128 blocks");
  CheckEq(world.Blocks2D().capacity(), std::size_t{128U}, "blocks2D_ capacity is exact 128 blocks");
  Check(world.Blocks2D()[0].x[0] == savedX0 && world.Blocks2D()[0].y[0] == savedY0 &&
            world.Blocks2D()[0].vx[0] == savedVx0,
        "Existing block 0 particle data stays bit-exact after blocks2D_ growth");

  rq.Clear();
  RenderParticleWorld(world, registry, rq, false);
  CheckEq(world.AllocatedVertexQuads(), 20480U, "20,000 quads rounds up to 5 * 4,096 = 20,480 quads in vertexScratch_");
  CheckEq(world.DroppedQuads(), 0U, "20,000 quads render with 0 dropped quads");
  CheckEq(rq.Size(), std::size_t{1U}, "20,000 flat-layer particles coalesce into 1 batch");
  CheckEq(rq.begin()->payload.particleBatch.vertexCount, 80000, "All 20,000 quads (80,000 verts) emitted");
  CheckEq(world.GetEstimatedMemoryBytes(),
          afterSmallRenderBytes + (std::size_t{64U} * sizeof(ParticleBlock2D)) +
              (std::size_t{16384U} * 4U * sizeof(SDL_Vertex)),
          "GetEstimatedMemoryBytes accurately tracks both blocks2D_ and vertexScratch_ growth");

  // 5. ClearActive returns all active blocks to freeBlocks_ and re-burst reuses grown arena cleanly.
  world.ClearActive();
  CheckEq(world.ActiveParticleCount(), 0U, "ClearActive zeroes active particles after growth");
  CheckEq(world.ActiveBlockCount(), 0U, "ClearActive zeroes active blocks after growth");
  bp.explicitCount = 20000U;
  CheckEq(world.Burst(fx, bp), 20000U, "Re-burst of 20,000 particles after ClearActive succeeds");
  CheckEq(world.AllocatedBlockCount(), 128U, "Re-burst reuses 128 allocated blocks without extra growth");

  // 6. Cap enforcement: 65,536 particles with 2.5D shadows caps blocks2D_ at 256 and vertexScratch_ at 81,920 quads.
  world.ClearActive();
  EmitterLayerDef shadowed = layer;
  shadowed.hasHeight = true;
  shadowed.drawShadow = true;
  shadowed.initialZ = {8.0F, 8.0F};
  const EffectId shFx = world.Effects().UpsertEffect("lazy_cap_fx", MakeSingleLayerEffect(shadowed));
  bp.explicitCount = 65536U;
  // Default height blocks = 128 (32,768 particles) -> emit 32,768 shadowed + 32,768 non-shadowed = 65,536 particles
  // (98,304 total quads needed > 81,920 quad cap).
  CheckEq(world.Burst(shFx, bp), 32768U, "Shadowed burst fills all 128 height blocks (32,768 particles)");
  CheckEq(world.Burst(fx, bp), 32768U, "2D burst fills remaining 128 blocks up to 65,536 cap");
  CheckEq(world.ActiveParticleCount(), 65536U, "Total active particles hit full 256-block capacity");
  CheckEq(world.AllocatedBlockCount(), 256U, "blocks2D_ grows up to exact 256 blocks");
  CheckEq(world.Blocks2D().capacity(), std::size_t{256U}, "blocks2D_ capacity never exceeds maxBlockCount_ (256)");
  rq.Clear();
  RenderParticleWorld(world, registry, rq, false);
  CheckEq(world.AllocatedVertexQuads(), ParticleWorld::kDefaultMaxQuads,
          "vertexScratch_ caps strictly at 81,920 quads");
  CheckEq(world.VertexScratch().capacity(), std::size_t{ParticleWorld::kDefaultMaxQuads} * 4U,
          "vertexScratch_ capacity never overshoots 81,920 quads");

  // 7. Hollow ring with non-zero unresolved textureSlot budgets 16 quads/particle and drops 0 quads.
  {
    ParticleWorld ringWorld;
    EmitterLayerDef ringLayer = EmitterLayerDef::MakeDefault();
    ringLayer.renderMode = ParticleRenderMode::Ring;
    ringLayer.materialId = 0U;
    ringLayer.textureSlot = 3U;  // Non-zero slot with no loaded SDL_Texture*
    ringLayer.lifetime = {1.0F, 1.0F};
    ringLayer.size = {20.0F, 20.0F};
    const EffectId ringFx = ringWorld.Effects().UpsertEffect("unresolved_ring_fx", MakeSingleLayerEffect(ringLayer));
    BurstParams ringBp{};
    ringBp.x = 640.0F;
    ringBp.y = 360.0F;
    ringBp.explicitCount = 300U;  // 300 * 16 = 4,800 quads (> single 4,096-quad increment)
    CheckEq(ringWorld.Burst(ringFx, ringBp), 300U, "Hollow ring burst emits 300 particles");
    rq.Clear();
    RenderParticleWorld(ringWorld, registry, rq, false);
    Check(ringWorld.AllocatedVertexQuads() >= 4800U,
          "Unresolved-texture hollow ring grows vertexScratch_ to cover 16 quads/particle");
    CheckEq(ringWorld.DroppedQuads(), 0U, "Unresolved-texture hollow ring renders all 4,800 quads with 0 drops");
  }
  registry.ValidateInvariants();
}

void TestParallelThresholdAndSpriteSingleHash() {
  // 1. Parallel vs serial bit-exact determinism above kParallelBlockThreshold (48 blocks = 12,288 particles).
  ParticleWorld wSerial;
  ParticleWorld wParallel;
  wSerial.SetSeed(9001U);
  wParallel.SetSeed(9001U);
  EmitterLayerDef detLayer = EmitterLayerDef::MakeDefault();
  detLayer.burstCount = 16384U;  // 64 blocks >= 48-block parallel threshold
  detLayer.lifetime = {1.0F, 1.0F};
  detLayer.speed = {40.0F, 120.0F};
  detLayer.gravityY = 50.0F;
  detLayer.drag = 0.75F;
  const EffectId fxS = wSerial.Effects().UpsertEffect("det64", MakeSingleLayerEffect(detLayer));
  const EffectId fxP = wParallel.Effects().UpsertEffect("det64", MakeSingleLayerEffect(detLayer));
  BurstParams detBp{};
  detBp.x = 640.0F;
  detBp.y = 360.0F;
  static_cast<void>(wSerial.Burst(fxS, detBp));
  static_cast<void>(wParallel.Burst(fxP, detBp));

  ThreadPool::SetForceSerial(true);
  StepWithClocks(wSerial, 0.05F, 0.05F, &ThreadPool::Instance());
  ThreadPool::SetForceSerial(false);
  StepWithClocks(wParallel, 0.05F, 0.05F, &ThreadPool::Instance());

  CheckEq(wSerial.ActiveParticleCount(), wParallel.ActiveParticleCount(),
          "64-block parallel vs serial particle counts match");
  bool allExact = (wSerial.ActiveBlockCount() == wParallel.ActiveBlockCount());
  for (std::size_t b = 0U; allExact && b < wSerial.ActiveBlocks().size(); ++b) {
    const std::uint16_t bs = wSerial.ActiveBlocks()[b];
    const std::uint16_t bpIdx = wParallel.ActiveBlocks()[b];
    const std::uint16_t cnt = wSerial.Headers()[bs].count;
    if (cnt != wParallel.Headers()[bpIdx].count) {
      allExact = false;
      break;
    }
    for (std::uint16_t p = 0U; p < cnt; ++p) {
      if (wSerial.Blocks2D()[bs].x[p] != wParallel.Blocks2D()[bpIdx].x[p] ||
          wSerial.Blocks2D()[bs].y[p] != wParallel.Blocks2D()[bpIdx].y[p] ||
          wSerial.Blocks2D()[bs].vx[p] != wParallel.Blocks2D()[bpIdx].vx[p] ||
          wSerial.Blocks2D()[bs].vy[p] != wParallel.Blocks2D()[bpIdx].vy[p]) {
        allExact = false;
        break;
      }
    }
  }
  Check(allExact, "64-block parallel vs serial particle simulation is bit-exact identical");

  // 2. Verify calibrated serial thresholds on trivial ECS systems and RenderSpriteSystem single-hash lookup.
  Check(TransformSystem::kFlatSerialBelowEntities >= 32768U, "TransformSystem serial cutoff >= 32768");
  Check(VelocityIntegrationSystem::kParallelSerialThreshold >= 32768U,
        "VelocityIntegrationSystem serial cutoff >= 32768");
  Check(AnimationSystem::kParallelSerialThreshold >= 32768U, "AnimationSystem serial cutoff >= 32768");
  Check(RenderPrimitiveSystem::kParallelSerialThreshold >= 32768U, "RenderPrimitiveSystem serial cutoff >= 32768");
  CheckEq(Registry::DefaultParallelSerialThreshold<VelocityIntegrationSystem>(),
          VelocityIntegrationSystem::kParallelSerialThreshold,
          "Registry picks up VelocityIntegrationSystem::kParallelSerialThreshold");
  CheckEq(Registry::DefaultParallelSerialThreshold<AnimationSystem>(), AnimationSystem::kParallelSerialThreshold,
          "Registry picks up AnimationSystem::kParallelSerialThreshold");
  CheckEq(Registry::DefaultParallelSerialThreshold<RenderPrimitiveSystem>(),
          RenderPrimitiveSystem::kParallelSerialThreshold,
          "Registry picks up RenderPrimitiveSystem::kParallelSerialThreshold");

  // Verify RenderSpriteSystem resolves texture changes cleanly across frames via Prepare() without double hashing.
  SDL_Surface* surf = SDL_CreateSurface(32, 32, SDL_PIXELFORMAT_RGBA32);
  SDL_Renderer* sdlRenderer = surf != nullptr ? SDL_CreateSoftwareRenderer(surf) : nullptr;
  if (sdlRenderer != nullptr) {
    Registry spriteReg;
    SetupCameraAndConfig(spriteReg);
    auto& am = spriteReg.Set<AssetManager>(AssetManager{});
    auto& cache = spriteReg.Set<SpriteRenderCache>(SpriteRenderCache{});
    auto& spriteRq = spriteReg.Set<RenderQueue>(RenderQueue(32U));
    spriteReg.RegisterParallelSystem<GlobalTransformComponent, SpriteComponent>(RenderSpriteSystem());

    SDL_Surface* sA = SDL_CreateSurface(8, 8, SDL_PIXELFORMAT_RGBA32);
    SDL_Surface* sB = SDL_CreateSurface(16, 16, SDL_PIXELFORMAT_RGBA32);
    SDL_Texture* rawA = SDL_CreateTextureFromSurface(sdlRenderer, sA);
    SDL_Texture* rawB = SDL_CreateTextureFromSurface(sdlRenderer, sB);
    SDL_DestroySurface(sA);
    SDL_DestroySurface(sB);

    const Entity e = spriteReg.CreateEntity();
    GlobalTransformComponent xf{};
    xf.position = {100.0F, 100.0F};
    SpriteComponent sp{};
    sp.assetId = "sprite_a";
    sp.width = 8.0F;
    sp.height = 8.0F;
    spriteReg.AddComponent(e, xf);
    spriteReg.AddComponent(e, sp);

    const std::uint64_t texGen = am.TextureGeneration();
    if (texGen != 0ULL) {
      cache.Store(e, rawA, SDL_FRect{0, 0, 0, 0}, texGen, "sprite_a");
      spriteReg.Update(1.0F / 60.0F);
      CheckEq(spriteRq.Size(), std::size_t{1U}, "RenderSpriteSystem emits visible sprite");
      CheckEq(spriteRq.begin()->payload.sprite.texture, rawA,
              "RenderSpriteSystem operator() reads cached texture directly from Prepare()");

      spriteReg.GetComponent<SpriteComponent>(e).assetId = "sprite_b";
      cache.Store(e, rawB, SDL_FRect{2, 4, 0, 0}, texGen, "sprite_b");
      spriteRq.Clear();
      spriteReg.Update(1.0F / 60.0F);
      CheckEq(spriteRq.begin()->payload.sprite.texture, rawB,
              "RenderSpriteSystem picks up updated assetId texture and atlas offset cleanly");
      Check(NearlyEqual(spriteRq.begin()->payload.sprite.srcRect.x, 2.0F) &&
                NearlyEqual(spriteRq.begin()->payload.sprite.srcRect.y, 4.0F),
            "RenderSpriteSystem applies cached atlasOffset");
    }

    SDL_DestroyTexture(rawA);
    SDL_DestroyTexture(rawB);
    SDL_DestroyRenderer(sdlRenderer);
  }
  if (surf != nullptr) {
    SDL_DestroySurface(surf);
  }
}

}  // namespace

OCTARINE_TEST_SUITE(ParticleWorldV2Test) {
  TestComponentAndArenaLayoutInvariants();
  TestBakedLutsLinearSteppedAndGuard();
  TestBlockArenaCompactionAndSimRandomIsolation();
  TestAllSixEmitShapes();
  TestHeight25DBounceShadowsAndVertexCapOverflow();
  TestLinearAtomicEnqueueBurstOverflowAndConcurrency();
  Test144HzVs60HzParityAndHitstopPauseFreeze();
  TestPoliciesAttractorsAndVisibilityPredicate();
  TestMultiChunkBatchShaderDataFallbackAndRenderModes();
  TestAttachmentSyncHandleControlsAndParallelDeterminism();
  TestReviewHardeningAndEnumCoverage();
  TestDelayedBurstQueueForStartDelay();
  TestDelayedBurstSkipsMutedLayerOnHotReload();
  TestHollowRingGeometryOnStandardRenderer();
  TestHollowRingMaterialFallbackAndOverflow();
  TestHeight25DShadowLayerAndVisibilityCulling();
  TestBurstParamsSpeedScale();
  TestLazyBlocksAndVertexScratchGrowth();
  TestParallelThresholdAndSpriteSingleHash();
  return octarine::test::ReportSummary("ParticleWorldV2Test");
}
