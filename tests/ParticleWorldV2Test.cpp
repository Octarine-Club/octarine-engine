#include <SDL3/SDL.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <sol/sol.hpp>
#include <thread>
#include <type_traits>
#include <vector>

#include "Components/CameraComponents.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/ParticleEmitterAttachment.h"
#include "Components/PositionComponent.h"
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
#include "Systems/InputSystem.h"
#include "Systems/Particles/ParticleEffectDef.h"
#include "Systems/Particles/ParticleTypes.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/Particles/ParticleWorldRender.h"
#include "Systems/Particles/ParticleWorldSim.h"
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
using octarine::particles::LayerAuthoringData;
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
  return octarine::test::ReportSummary("ParticleWorldV2Test");
}
