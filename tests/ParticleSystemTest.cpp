#include <SDL3/SDL.h>
#include <SDL3_image/SDL_image.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sol/sol.hpp>
#include <string>
#include <thread>
#include <vector>

#include "AssetManager/AssetManager.h"
#include "Components/CameraComponents.h"
#include "Components/CameraFollowComponent.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/ParticleEmitterAttachment.h"
#include "Components/PositionComponent.h"
#include "Components/ViewportInfo.h"
#include "ECS/Context.h"
#include "ECS/Registry.h"
#include "Engine/FrameLoop.h"
#include "EventBus/EventBus.h"
#include "Game/EngineContext.h"
#include "Game/EngineOptions.h"
#include "Game/GameConfig.h"
#include "General/BlendMode.h"
#include "General/SimRandom.h"
#include "General/ThreadPool.h"
#include "Lua/Bindings/LuaComponentRegistry.h"
#include "Lua/Bindings/ParticleEmitterLuaBinding.h"
#include "Lua/HotReload/ParticleEffectHotReload.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/Modules/CameraAndReplayLuaBinding.h"
#include "Lua/Particles/ParticlePresetLoader.h"
#include "Renderer/RenderQueue.h"
#include "Systems/CameraFollowSystem.h"
#include "Systems/InputRecorder.h"
#include "Systems/InputSystem.h"
#include "Systems/ParticleSimulationSystem.h"
#include "Systems/Particles/ParticleEffectDef.h"
#include "Systems/Particles/ParticleTypes.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/Particles/ParticleWorldRender.h"
#include "Systems/Particles/ParticleWorldSim.h"
#include "Systems/RenderParticleSystem.h"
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
using octarine::particles::EffectId;
using octarine::particles::EmitShapeType;
using octarine::particles::EmitterClock;
using octarine::particles::EmitterLayerDef;
using octarine::particles::FloatKeyframe;
using octarine::particles::LoadPresetsFromBuffer;
using octarine::particles::LoadPresetsFromDir;
using octarine::particles::LoadPresetsFromFile;
using octarine::particles::ParticleEffectDef;
using octarine::particles::ParticleEffectHotReload;
using octarine::particles::ParticleEffectRegistry;
using octarine::particles::ParticleEmitterAttachment;
using octarine::particles::ParticleHandle;
using octarine::particles::ParticleRenderMode;
using octarine::particles::ParticleWorld;
using octarine::particles::RenderParticleWorld;
using octarine::particles::SerializeEffectsToLua;
using octarine::particles::SerializeEffectToLua;
using octarine::particles::SpawnParams;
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

void WriteTextFile(const std::filesystem::path& path, const std::string& content) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

void TestBlockArenaCompactionReuseAndVertexCap() {
  Registry registry;
  SetupCameraAndConfig(registry);
  auto& queue = registry.Set<RenderQueue>(RenderQueue(256U));
  auto& world = registry.Set<ParticleWorld>(ParticleWorld(16U, 8U));
  world.SetSeed(42U);

  EmitterLayerDef layer = EmitterLayerDef::MakeDefault();
  layer.burstCount = 600U;  // Spans 3 blocks (256 + 256 + 88)
  layer.lifetime = {0.10F, 0.50F};
  layer.speed = {20.0F, 60.0F};
  const EffectId fx = world.Effects().UpsertEffect("compaction_fx", MakeSingleLayerEffect(layer));

  const auto* arenaPtrBefore = world.Blocks2D().data();
  const std::size_t arenaCapBefore = world.Blocks2D().size();

  BurstParams bp{};
  bp.x = 300.0F;
  bp.y = 300.0F;
  CheckEq(world.Burst(fx, bp), 600U, "Burst allocates 600 particles across 3 256-particle blocks");
  CheckEq(world.ActiveBlockCount(), 3U, "600 particles occupy exactly 3 blocks");

  // Mid-lifetime swap-pop compaction removes expired particles while keeping live slots valid.
  StepWithClocks(world, 0.25F, 0.25F, nullptr);
  const std::uint32_t midCount = world.ActiveParticleCount();
  Check(midCount > 0U && midCount < 600U, "Swap-pop compaction removes expired particles mid-block");
  bool allLiveValid = true;
  for (const std::uint16_t bIdx : world.ActiveBlocks()) {
    for (std::uint16_t i = 0U; i < world.Headers()[bIdx].count; ++i) {
      if (world.Blocks2D()[bIdx].t[i] >= 1.0F || !std::isfinite(world.Blocks2D()[bIdx].x[i])) {
        allLiveValid = false;
      }
    }
  }
  Check(allLiveValid, "Compacted blocks retain only live particles with valid positions");

  // Expire all particles and verify O(1) free-list reuse with zero arena growth.
  StepWithClocks(world, 0.35F, 0.35F, nullptr);
  CheckEq(world.ActiveParticleCount(), 0U, "All expired particles compacted out");
  CheckEq(world.ActiveBlockCount(), 0U, "Empty blocks returned to O(1) free list");

  CheckEq(world.Burst(fx, bp), 600U, "Re-burst reuses reclaimed free-list blocks cleanly");
  CheckEq(world.ActiveBlockCount(), 3U, "Re-burst occupies 3 recycled blocks");
  CheckEq(world.Blocks2D().data(), arenaPtrBefore, "Block arena pointer never reallocates on reuse");
  CheckEq(world.Blocks2D().size(), arenaCapBefore, "Block arena size remains fixed on reuse");

  // Vertex scratch cap overflow (vertWrite + 4 <= maxVerts): 10 shadowed particles = 20 quads vs 6-quad cap -> 14 drop.
  world.ClearActive();
  world.ResetTelemetryCounters();
  EmitterLayerDef shadowLayer = EmitterLayerDef::MakeDefault();
  shadowLayer.lifetime = {1.0F, 1.0F};
  shadowLayer.hasHeight = true;
  shadowLayer.drawShadow = true;
  shadowLayer.initialZ = {10.0F, 10.0F};
  shadowLayer.size = {6.0F, 6.0F};
  const EffectId shadowFx = world.Effects().UpsertEffect("cap_shadow_fx", MakeSingleLayerEffect(shadowLayer));

  world.SetVertexScratchMaxQuadsForTest(6U);
  const SDL_Vertex* scratchBefore = world.VertexScratch().data();
  bp.explicitCount = 10U;
  static_cast<void>(world.Burst(shadowFx, bp));

  RenderParticleSystem renderSys;
  ContextFacade ctx(&registry, 1.0F / 60.0F, nullptr, nullptr);
  queue.Clear();
  renderSys(ctx);

  CheckEq(world.VertexScratch().data(), scratchBefore, "Vertex scratch buffer NEVER reallocates on cap overflow");
  CheckEq(world.DroppedQuads(), 14U, "Vertex cap overflow increments droppedQuads accurately (20 needed - 6 cap = 14)");
}

void TestBakedLutsLinearSteppedAndClamping() {
  BakedFloatLut linearLut{};
  ParticleEffectRegistry::BakeFloatLut({{0.0F, 0.0F}, {0.5F, 1.0F}, {1.0F, 0.25F}}, CurveInterp::Linear, linearLut);
  Check(NearlyEqual(linearLut.samples[64], linearLut.samples[63], 1e-6F), "Linear float LUT guard [64] == [63]");
  Check(NearlyEqual(linearLut.Sample(0.0F), 0.0F, 0.02F), "Linear float LUT t=0.0");
  Check(NearlyEqual(linearLut.Sample(0.5F), 1.0F, 0.02F), "Linear float LUT t=0.5");
  Check(NearlyEqual(linearLut.Sample(1.0F), 0.25F, 0.02F), "Linear float LUT t=1.0");
  Check(NearlyEqual(linearLut.Sample(-2.0F), 0.0F, 0.02F), "Linear float LUT clamps t < 0");
  Check(NearlyEqual(linearLut.Sample(3.0F), 0.25F, 0.02F), "Linear float LUT clamps t > 1");

  BakedFloatLut stepLut{};
  ParticleEffectRegistry::BakeFloatLut({{0.0F, 1.0F}, {0.5F, 4.0F}, {1.0F, 9.0F}}, CurveInterp::Step, stepLut);
  Check(NearlyEqual(stepLut.samples[64], stepLut.samples[63], 1e-6F), "Stepped float LUT guard [64] == [63]");
  Check(NearlyEqual(stepLut.Sample(0.0F), 1.0F, 1e-5F), "Stepped float LUT t=0.0");
  Check(NearlyEqual(stepLut.Sample(0.25F), 1.0F, 1e-5F), "Stepped float LUT holds 1.0 before step");
  Check(NearlyEqual(stepLut.Sample(0.75F), 4.0F, 1e-5F), "Stepped float LUT jumps to 4.0 after step");
  Check(NearlyEqual(stepLut.Sample(1.0F), 9.0F, 1e-5F), "Stepped float LUT reaches 9.0 at t=1.0");
  Check(NearlyEqual(stepLut.Sample(-1.0F), 1.0F, 1e-5F), "Stepped float LUT clamps negative t");
  Check(NearlyEqual(stepLut.Sample(5.0F), 9.0F, 1e-5F), "Stepped float LUT clamps t > 1");

  BakedColorLut colorLin{};
  ParticleEffectRegistry::BakeColorLut(
      {
          ColorKeyframe{0.0F, SDL_FColor{1.0F, 0.0F, 0.2F, 1.0F}},
          ColorKeyframe{1.0F, SDL_FColor{0.0F, 1.0F, 0.8F, 0.0F}},
      },
      CurveInterp::Linear, colorLin);
  Check(NearlyEqual(colorLin.samples[64].g, colorLin.samples[63].g, 1e-6F), "Linear color LUT guard [64] == [63]");
  const SDL_FColor cMid = colorLin.Sample(0.5F);
  Check(NearlyEqual(cMid.r, 0.5F, 0.02F) && NearlyEqual(cMid.g, 0.5F, 0.02F) && NearlyEqual(cMid.b, 0.5F, 0.02F) &&
            NearlyEqual(cMid.a, 0.5F, 0.02F),
        "Linear color LUT midpoint t=0.5");
  Check(NearlyEqual(colorLin.Sample(-1.0F).r, 1.0F, 1e-4F) && NearlyEqual(colorLin.Sample(2.0F).g, 1.0F, 1e-4F),
        "Linear color LUT clamps out-of-range t");

  BakedColorLut colorStep{};
  ParticleEffectRegistry::BakeColorLut(
      {
          ColorKeyframe{0.0F, SDL_FColor{1.0F, 0.0F, 0.0F, 1.0F}},
          ColorKeyframe{0.5F, SDL_FColor{0.0F, 0.0F, 1.0F, 0.5F}},
          ColorKeyframe{1.0F, SDL_FColor{0.0F, 1.0F, 0.0F, 0.25F}},
      },
      CurveInterp::Step, colorStep);
  Check(NearlyEqual(colorStep.Sample(0.25F).r, 1.0F, 1e-5F) && NearlyEqual(colorStep.Sample(0.75F).b, 1.0F, 1e-5F),
        "Stepped color LUT preserves quantized palette stops");
}

void TestAllSixEmissionShapes() {
  ParticleWorld world(16U, 4U);
  world.SetSeed(101U);

  const auto spawnShape = [&](const char* name, const EmitterLayerDef& layer) {
    world.ClearActive();
    const EffectId fx = world.Effects().UpsertEffect(name, MakeSingleLayerEffect(layer));
    BurstParams bp{};
    bp.x = 500.0F;
    bp.y = 400.0F;
    bp.explicitCount = 64U;
    static_cast<void>(world.Burst(fx, bp));
    return world.ActiveBlocks()[0];
  };

  // 1. Point
  {
    EmitterLayerDef l = EmitterLayerDef::MakeDefault();
    l.shapeType = EmitShapeType::Point;
    const std::uint16_t b = spawnShape("shape_point", l);
    Check(NearlyEqual(world.Blocks2D()[b].x[0], 500.0F) && NearlyEqual(world.Blocks2D()[b].y[0], 400.0F),
          "Point shape spawns at exact origin");
  }
  // 2. Circle
  {
    EmitterLayerDef l = EmitterLayerDef::MakeDefault();
    l.shapeType = EmitShapeType::Circle;
    l.shapeRadius = 40.0F;
    const std::uint16_t b = spawnShape("shape_circle", l);
    bool ok = true;
    for (std::uint16_t i = 0U; i < world.Headers()[b].count; ++i) {
      if (std::hypot(world.Blocks2D()[b].x[i] - 500.0F, world.Blocks2D()[b].y[i] - 400.0F) > 40.05F) ok = false;
    }
    Check(ok, "Circle shape spawns within radius");
  }
  // 3. Ring (perimeter + annulus)
  {
    EmitterLayerDef l = EmitterLayerDef::MakeDefault();
    l.shapeType = EmitShapeType::Ring;
    l.shapeRadius = 30.0F;
    l.shapeInnerRadius = 15.0F;
    const std::uint16_t b = spawnShape("shape_ring", l);
    bool ok = true;
    for (std::uint16_t i = 0U; i < world.Headers()[b].count; ++i) {
      const float d = std::hypot(world.Blocks2D()[b].x[i] - 500.0F, world.Blocks2D()[b].y[i] - 400.0F);
      if (d < 14.95F || d > 30.05F) ok = false;
    }
    Check(ok, "Ring shape spawns within [innerRadius, outerRadius]");
  }
  // 4. Box
  {
    EmitterLayerDef l = EmitterLayerDef::MakeDefault();
    l.shapeType = EmitShapeType::Box;
    l.shapeWidth = 80.0F;
    l.shapeHeight = 30.0F;
    const std::uint16_t b = spawnShape("shape_box", l);
    bool ok = true;
    for (std::uint16_t i = 0U; i < world.Headers()[b].count; ++i) {
      if (std::abs(world.Blocks2D()[b].x[i] - 500.0F) > 40.05F ||
          std::abs(world.Blocks2D()[b].y[i] - 400.0F) > 15.05F) {
        ok = false;
      }
    }
    Check(ok, "Box shape spawns within width x height bounds");
  }
  // 5. Line
  {
    EmitterLayerDef l = EmitterLayerDef::MakeDefault();
    l.shapeType = EmitShapeType::Line;
    l.shapeWidth = 100.0F;
    const std::uint16_t b = spawnShape("shape_line", l);
    bool ok = true;
    for (std::uint16_t i = 0U; i < world.Headers()[b].count; ++i) {
      if (std::abs(world.Blocks2D()[b].x[i] - 500.0F) > 50.05F || std::abs(world.Blocks2D()[b].y[i] - 400.0F) > 0.01F) {
        ok = false;
      }
    }
    Check(ok, "Line shape spawns along segment");
  }
  // 6. Cone
  {
    EmitterLayerDef l = EmitterLayerDef::MakeDefault();
    l.shapeType = EmitShapeType::Cone;
    l.shapeAngleSpread = 0.25F;
    l.speed = {100.0F, 100.0F};
    const std::uint16_t b = spawnShape("shape_cone", l);
    bool ok = true;
    for (std::uint16_t i = 0U; i < world.Headers()[b].count; ++i) {
      if (std::abs(std::atan2(world.Blocks2D()[b].vy[i], world.Blocks2D()[b].vx[i])) > 0.26F) ok = false;
    }
    Check(ok, "Cone shape constrains velocities within angle spread");
  }
}

void TestHeight25DBounceSettleAndShadows() {
  Registry registry;
  SetupCameraAndConfig(registry);
  RenderQueue rq(256U);
  ParticleWorld world(8U, 4U);
  world.SetSeed(7U);

  EmitterLayerDef l = EmitterLayerDef::MakeDefault();
  l.burstCount = 1U;
  l.lifetime = {3.0F, 3.0F};
  l.speed = {100.0F, 100.0F};
  l.angleRad = {0.0F, 0.0F};
  l.hasHeight = true;
  l.drawShadow = true;
  l.initialZ = {16.0F, 16.0F};
  l.initialVz = {-200.0F, -200.0F};
  l.gravityZ = -500.0F;
  l.restitution = 0.45F;
  l.groundFriction = 0.55F;
  l.zScale = 1.0F;
  l.size = {8.0F, 8.0F};
  const EffectId fx = world.Effects().UpsertEffect("shards_25d", MakeSingleLayerEffect(l));

  BurstParams bp{};
  bp.x = 300.0F;
  bp.y = 300.0F;
  static_cast<void>(world.Burst(fx, bp));
  CheckEq(world.ActiveHeightBlockCount(), 1U, "2.5D layer allocates opt-in height side-arena block");

  RenderParticleWorld(world, registry, rq, false);
  CheckEq(rq.Size(), static_cast<std::size_t>(1U), "Shadow + elevated body coalesce in 1 PARTICLE_BATCH");
  const auto& cmd = rq.begin()->payload.particleBatch;
  CheckEq(cmd.vertexCount, 8, "2.5D shadowed particle emits 2 quads (8 vertices)");
  const float shadowY = 0.5F * (cmd.vertices[0].position.y + cmd.vertices[2].position.y);
  const float bodyY = 0.5F * (cmd.vertices[4].position.y + cmd.vertices[6].position.y);
  Check(NearlyEqual(shadowY, 300.0F, 0.5F), "Ground shadow sits on ground plane y=300");
  Check(NearlyEqual(bodyY, 284.0F, 0.5F), "2.5D elevated body renders at y - z*zScale = 284");

  // First bounce: vz reverses with restitution and vx dampens by groundFriction.
  StepWithClocks(world, 0.1F, 0.1F, nullptr);
  const std::uint16_t bIdx = world.ActiveBlocks()[0];
  const std::uint16_t hIdx = world.Headers()[bIdx].heightBlockIdx;
  Check(world.BlocksHeight()[hIdx].vz[0] > 0.0F, "2.5D bounce reverses vertical velocity via restitution");
  Check(world.Blocks2D()[bIdx].vx[0] < 90.0F, "2.5D bounce dampens horizontal speed via groundFriction");

  // Repeated stepping settles the particle cleanly onto the ground plane z == 0.
  for (int i = 0; i < 120; ++i) {
    StepWithClocks(world, 1.0F / 60.0F, 1.0F / 60.0F, nullptr);
  }
  Check(world.BlocksHeight()[hIdx].z[0] <= 0.1F, "2.5D particle settles onto ground plane z == 0");
  Check(world.Blocks2D()[bIdx].vx[0] < 10.0F, "Repeated ground bounces settle horizontal velocity");
}

void TestStretchedSnapAndFlipbook() {
  Registry registry;
  SetupCameraAndConfig(registry);
  RenderQueue rq(256U);
  rq.SetLayerYSort(5U, false);
  ParticleWorld world(16U, 4U);
  world.SetSeed(19U);

  // 1. Velocity stretch + pixel snapping.
  EmitterLayerDef stretch = EmitterLayerDef::MakeDefault();
  stretch.layer = 5;
  stretch.renderMode = ParticleRenderMode::Stretched;
  stretch.speed = {200.0F, 200.0F};
  stretch.angleRad = {0.0F, 0.0F};
  stretch.size = {4.0F, 4.0F};
  stretch.minStretch = 1.0F;
  stretch.stretchScale = 0.02F;  // stretch = 1 + 4 = 5 -> width=20, height=4
  stretch.snapToPixel = true;
  const EffectId stretchFx = world.Effects().UpsertEffect("stretch_snap", MakeSingleLayerEffect(stretch));

  BurstParams bp{};
  bp.x = 100.3F;
  bp.y = 200.7F;
  bp.explicitCount = 1U;
  static_cast<void>(world.Burst(stretchFx, bp));
  RenderParticleWorld(world, registry, rq, false);
  const auto& stCmd = rq.begin()->payload.particleBatch;
  const float spanX = std::abs(stCmd.vertices[1].position.x - stCmd.vertices[0].position.x);
  const float spanY = std::abs(stCmd.vertices[3].position.y - stCmd.vertices[0].position.y);
  const float centerX = 0.5F * (stCmd.vertices[0].position.x + stCmd.vertices[2].position.x);
  const float centerY = 0.5F * (stCmd.vertices[0].position.y + stCmd.vertices[2].position.y);
  Check(NearlyEqual(spanX, 20.0F, 0.1F) && NearlyEqual(spanY, 4.0F, 0.1F),
        "Stretched mode aligns and stretches quad along velocity");
  Check(NearlyEqual(centerX, 100.0F, 1e-4F) && NearlyEqual(centerY, 201.0F, 1e-4F),
        "snapToPixel snaps fractional particle coordinates to integer pixels");

  // 2. Flipbook frame selection with real software SDL_Texture.
  const std::filesystem::path fbTmp = std::filesystem::temp_directory_path() / "oct_particle_fb_test.png";
  SDL_Surface* surf = SDL_CreateSurface(8, 8, SDL_PIXELFORMAT_RGBA32);
  SDL_Renderer* swRenderer = (surf != nullptr) ? SDL_CreateSoftwareRenderer(surf) : nullptr;
  Check(surf != nullptr && swRenderer != nullptr, "Software SDL_Renderer created for flipbook UV test");
  if (surf != nullptr && swRenderer != nullptr) {
    SDL_FillSurfaceRect(surf, nullptr, SDL_MapSurfaceRGBA(surf, 255, 255, 255, 255));
    IMG_SavePNG(surf, fbTmp.string().c_str());

    AssetManager am;
    am.AddTexture(swRenderer, "fb_sheet", fbTmp.string());

    world.ClearActive();
    ParticleEffectDef fbDef = ParticleEffectDef::MakeDefault();
    fbDef.layerCount = 1U;
    fbDef.layers[0].layer = 5;
    fbDef.layers[0].renderMode = ParticleRenderMode::Sprite;
    fbDef.layers[0].flipbookCols = 2U;
    fbDef.layers[0].flipbookRows = 2U;
    fbDef.layers[0].lifetime = {1.0F, 1.0F};
    fbDef.layers[0].size = {8.0F, 8.0F};
    octarine::particles::EffectAuthoringData fbAuth{};
    fbAuth.name = "flipbook_fx";
    fbAuth.layers.resize(1U);
    fbAuth.layers[0].textureAssetId = "fb_sheet";
    const EffectId fbFx = world.Effects().UpsertEffect("flipbook_fx", fbDef, fbAuth);
    world.RefreshTextures(&am);

    bp.x = 200.0F;
    bp.y = 200.0F;
    static_cast<void>(world.Burst(fbFx, bp));
    rq.Clear();
    RenderParticleWorld(world, registry, rq, false);
    const auto& fbCmd0 = rq.begin()->payload.particleBatch;
    Check(NearlyEqual(fbCmd0.vertices[0].tex_coord.x, 0.0F) && NearlyEqual(fbCmd0.vertices[0].tex_coord.y, 0.0F) &&
              NearlyEqual(fbCmd0.vertices[2].tex_coord.x, 0.5F) && NearlyEqual(fbCmd0.vertices[2].tex_coord.y, 0.5F),
          "Flipbook t=0 selects frame 0 UV tile [0..0.5, 0..0.5]");

    StepWithClocks(world, 0.6F, 0.6F, nullptr);  // t=0.6 -> frame index floor(0.6 * 4) = 2 (col 0, row 1)
    rq.Clear();
    RenderParticleWorld(world, registry, rq, false);
    const auto& fbCmd2 = rq.begin()->payload.particleBatch;
    Check(NearlyEqual(fbCmd2.vertices[0].tex_coord.x, 0.0F) && NearlyEqual(fbCmd2.vertices[0].tex_coord.y, 0.5F) &&
              NearlyEqual(fbCmd2.vertices[2].tex_coord.x, 0.5F) && NearlyEqual(fbCmd2.vertices[2].tex_coord.y, 1.0F),
          "Flipbook t=0.6 advances to frame 2 UV tile [0..0.5, 0.5..1.0]");

    am.ClearAssets();
    SDL_DestroyRenderer(swRenderer);
    std::error_code ec;
    std::filesystem::remove(fbTmp, ec);
  }
  if (surf != nullptr) {
    SDL_DestroySurface(surf);
  }
}

void TestShaderDataFallbackAndPointAttractor() {
  Registry registry;
  SetupCameraAndConfig(registry);
  RenderQueue rq(256U);
  rq.SetLayerYSort(5U, false);
  ParticleWorld world(16U, 4U);
  world.SetSeed(23U);

  // 1. ShaderData GPU packing + automatic RGBA fallback on non-GPU backends.
  EmitterLayerDef sd = EmitterLayerDef::MakeDefault();
  sd.layer = 5;
  sd.lifetime = {1.0F, 1.0F};
  sd.speed = {100.0F, 100.0F};
  sd.shaderSpeedRef = 200.0F;
  sd.renderMode = ParticleRenderMode::Ring;
  sd.vertexColorMode = VertexColorMode::ShaderData;
  sd.materialId = 3U;
  sd.colorLut.FillConstant(SDL_FColor{0.25F, 0.75F, 0.50F, 0.85F});
  const EffectId sdFx = world.Effects().UpsertEffect("shader_data_fx", MakeSingleLayerEffect(sd));

  BurstParams bp{};
  bp.x = 300.0F;
  bp.y = 300.0F;
  bp.explicitCount = 1U;
  static_cast<void>(world.Burst(sdFx, bp));
  StepWithClocks(world, 0.25F, 0.25F, nullptr);

  RenderParticleWorld(world, registry, rq, /*rendererIsGpu=*/true);
  const auto& gpuCmd = rq.begin()->payload.particleBatch;
  Check(NearlyEqual(gpuCmd.vertices[0].color.r, 0.25F, 1e-3F) &&
            NearlyEqual(gpuCmd.vertices[0].color.b, 0.50F, 1e-3F) &&
            NearlyEqual(gpuCmd.vertices[0].color.a, 0.85F, 1e-3F),
        "ShaderData packs (age_t, seed01, speedNorm, alpha) on GPU backend");

  rq.Clear();
  RenderParticleWorld(world, registry, rq, /*rendererIsGpu=*/false);
  const auto& swCmd = rq.begin()->payload.particleBatch;
  Check(NearlyEqual(swCmd.vertices[0].color.r, 0.25F, 1e-3F) && NearlyEqual(swCmd.vertices[0].color.g, 0.75F, 1e-3F) &&
            NearlyEqual(swCmd.vertices[0].color.b, 0.50F, 1e-3F) &&
            NearlyEqual(swCmd.vertices[0].color.a, 0.85F, 1e-3F),
        "ShaderData transparently falls back to colorLut RGBA on non-GPU backends");

  // 2. Point attractor pull + channel mask + killRadius.
  world.ClearActive();
  EmitterLayerDef attrLayer = EmitterLayerDef::MakeDefault();
  attrLayer.lifetime = {2.0F, 2.0F};
  attrLayer.attractorMask = 0x01U;
  const EffectId attrFx = world.Effects().UpsertEffect("attr_wisp", MakeSingleLayerEffect(attrLayer));

  bp.x = 100.0F;
  bp.y = 100.0F;
  static_cast<void>(world.Burst(attrFx, bp));

  AttractorDesc attrDesc{};
  attrDesc.x = 150.0F;
  attrDesc.y = 100.0F;
  attrDesc.strength = 450.0F;
  attrDesc.tangentStrength = 150.0F;
  attrDesc.radius = 200.0F;
  attrDesc.killRadius = 6.0F;
  attrDesc.channelMask = 0x01U;
  const AttractorHandle ah = world.AddAttractor(attrDesc);

  StepWithClocks(world, 0.1F, 0.1F, nullptr);
  const std::uint16_t b = world.ActiveBlocks()[0];
  Check(world.Blocks2D()[b].vx[0] > 0.0F && world.Blocks2D()[b].vy[0] > 0.0F,
        "Point attractor pulls radially (+vx) and swirls tangentially (+vy)");

  attrDesc.x = world.Blocks2D()[b].x[0];
  attrDesc.y = world.Blocks2D()[b].y[0];
  Check(world.UpdateAttractor(ah, attrDesc), "UpdateAttractor repositions live attractor");
  StepWithClocks(world, 0.016F, 0.016F, nullptr);
  CheckEq(world.ActiveParticleCount(), 0U, "Attractor killRadius removes arriving particles");
  Check(world.RemoveAttractor(ah), "RemoveAttractor releases attractor slot");
}

void TestClockContract144HzVs60HzAndPauseFreeze() {
  EmitterLayerDef l = EmitterLayerDef::MakeDefault();
  l.burstCount = 1U;
  l.lifetime = {1.0F, 1.0F};
  l.speed = {120.0F, 120.0F};
  l.angleRad = {0.0F, 0.0F};
  l.drag = 1.5F;

  ParticleWorld w60(4U, 2U);
  ParticleWorld w144(4U, 2U);
  w60.SetSeed(17U);
  w144.SetSeed(17U);
  const EffectId fx60 = w60.Effects().UpsertEffect("clk", MakeSingleLayerEffect(l, EmitterClock::Sim));
  const EffectId fx144 = w144.Effects().UpsertEffect("clk", MakeSingleLayerEffect(l, EmitterClock::Sim));

  BurstParams bp{};
  static_cast<void>(w60.Burst(fx60, bp));
  static_cast<void>(w144.Burst(fx144, bp));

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
  Check(NearlyEqual(t60, t144, 1e-3F), "EmitterClock::Sim advances identically across 60Hz vs 144Hz");
  Check(NearlyEqual(vx60, vx144, 0.1F), "Exponential drag matches across 60Hz vs 144Hz");

  // Full FrameLoop + ParticleSimulationSystem integration: hitstop (timeScale==0), engine pause, and ECS pause.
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
  const EffectId simFx = world.Effects().UpsertEffect("sim_clk", MakeSingleLayerEffect(l, EmitterClock::Sim));
  const EffectId uiFx = world.Effects().UpsertEffect("ui_clk", MakeSingleLayerEffect(l, EmitterClock::Unscaled));
  static_cast<void>(world.Burst(simFx, bp));
  static_cast<void>(world.Burst(uiFx, bp));

  auto presHandle = reg.RegisterBulkSystem(ParticleSimulationSystem{});
  reg.SetPhase(presHandle, SystemPhase::Presentation);
  FrameLoop loop(nullptr, &reg, eventBus.get(), nullptr, nullptr, lua);

  // 144Hz 0-sim-step frame still advances Sim particles smoothly.
  CheckEq(loop.Update(1.0F / 144.0F), 0, "144Hz tick runs 0 fixed sim steps");
  const float simAge1 = world.Blocks2D()[world.ActiveBlocks()[0]].t[0];
  Check(simAge1 > 0.005F, "EmitterClock::Sim advances smoothly on 144Hz presentation frame");

  // Hitstop (timeScale == 0.0F): Sim freezes, Unscaled continues.
  reg.Get<GameConfig>().GetEngineOptions().timeScale = 0.0F;
  const float uiAge1 = world.Blocks2D()[world.ActiveBlocks()[1]].t[0];
  loop.Update(0.05F);
  Check(NearlyEqual(world.Blocks2D()[world.ActiveBlocks()[0]].t[0], simAge1, 1e-6F),
        "EmitterClock::Sim freezes on timeScale == 0");
  Check(world.Blocks2D()[world.ActiveBlocks()[1]].t[0] > uiAge1 + 0.04F,
        "EmitterClock::Unscaled continues during hitstop");

  // Engine freeze-frame pause (options.isPaused == true): FrameLoop publishes simClockDt == 0 and skips
  // Presentation; invoking Presentation directly (e.g. Particle Studio) keeps Sim frozen while Unscaled advances.
  reg.Get<GameConfig>().GetEngineOptions().timeScale = 1.0F;
  reg.Get<GameConfig>().GetEngineOptions().isPaused = true;
  const float uiAge2 = world.Blocks2D()[world.ActiveBlocks()[1]].t[0];
  loop.Update(0.05F);
  Check(NearlyEqual(reg.Get<FrameTimingState>().simClockDt, 0.0F, 1e-6F),
        "FrameLoop publishes simClockDt == 0 when options.isPaused is true");
  Check(NearlyEqual(world.Blocks2D()[world.ActiveBlocks()[0]].t[0], simAge1, 1e-6F),
        "EmitterClock::Sim freezes when options.isPaused is true");
  reg.UpdatePresentation(0.05F);
  Check(NearlyEqual(world.Blocks2D()[world.ActiveBlocks()[0]].t[0], simAge1, 1e-6F),
        "EmitterClock::Sim stays frozen during direct presentation tick while options.isPaused is true");
  Check(world.Blocks2D()[world.ActiveBlocks()[1]].t[0] > uiAge2 + 0.04F,
        "EmitterClock::Unscaled advances during direct presentation tick while options.isPaused is true");

  // ECS Registry pause (context.IsPaused()): Sim freezes, Unscaled continues.
  reg.Get<GameConfig>().GetEngineOptions().isPaused = false;
  reg.SetPaused(true);
  const float uiAge3 = world.Blocks2D()[world.ActiveBlocks()[1]].t[0];
  loop.Update(0.05F);
  Check(NearlyEqual(world.Blocks2D()[world.ActiveBlocks()[0]].t[0], simAge1, 1e-6F),
        "EmitterClock::Sim freezes when ECS Registry is paused");
  Check(world.Blocks2D()[world.ActiveBlocks()[1]].t[0] > uiAge3 + 0.04F,
        "EmitterClock::Unscaled continues when ECS Registry is paused");
}

void TestPoliciesReducedFlashQualityTierAndVisibility() {
  Registry registry;
  SetupCameraAndConfig(registry);
  RenderQueue rq(256U);
  ParticleWorld world(8U, 2U);
  world.SetSeed(29U);

  ParticleEffectDef def = ParticleEffectDef::MakeDefault();
  def.layerCount = 2U;

  // Layer 0: additive sparks with reduced_flash override (Add -> Blend, alpha cap 0.5, count 0.5, size 0.5)
  EmitterLayerDef& sparks = def.layers[0];
  sparks.burstCount = 20U;
  sparks.lifetime = {1.0F, 1.0F};
  sparks.size = {10.0F, 10.0F};
  sparks.qualityMinTier = 2U;
  sparks.blendMode = BlendMode::Add;
  sparks.colorLut.FillConstant(SDL_FColor{1.0F, 1.0F, 1.0F, 0.8F});
  sparks.reducedFlash.countScale = 0.5F;
  sparks.reducedFlash.alphaScale = 0.5F;
  sparks.reducedFlash.sizeScale = 0.5F;
  sparks.reducedFlash.hasBlendOverride = true;
  sparks.reducedFlash.blendOverride = BlendMode::Blend;

  // Layer 1: bright screen flash layer skipped entirely under reduced_flash (disableLayer = true)
  EmitterLayerDef& flash = def.layers[1];
  flash.burstCount = 10U;
  flash.lifetime = {1.0F, 1.0F};
  flash.qualityMinTier = 0U;
  flash.blendMode = BlendMode::Add;
  flash.reducedFlash.disableLayer = true;

  const EffectId fx = world.Effects().UpsertEffect("policy_compound", def);

  BurstParams bp{};
  bp.x = 120.0F;
  bp.y = 120.0F;

  // Quality tier 1: Layer 0 gated out (min_tier = 2), Layer 1 allowed -> 10 particles.
  world.SetQualityTier(1U);
  world.SetReducedFlash(false);
  CheckEq(world.Burst(fx, bp), 10U, "QualityTier gates out layers with qualityMinTier > qualityTier");

  // Reduced flash enabled at Quality tier 2: Layer 1 skipped (disableLayer), Layer 0 spawns 20*0.5=10 with Blend + cap.
  world.ClearActive();
  world.SetQualityTier(2U);
  world.SetReducedFlash(true);
  CheckEq(world.Burst(fx, bp), 10U, "reduced_flash skips disableLayer flash layer and applies per-layer countScale");

  RenderParticleWorld(world, registry, rq, false);
  CheckEq(rq.Size(), static_cast<std::size_t>(1U), "ReducedFlash submits 1 coalesced batch");
  const auto& rfCmd = rq.begin()->payload.particleBatch;
  CheckEq(rfCmd.blendMode, SDL_BLENDMODE_BLEND, "reduced_flash overrides Add -> Blend");
  Check(NearlyEqual(rfCmd.vertices[0].color.a, 0.4F, 1e-3F), "reduced_flash applies alphaScale cap (0.8 * 0.5 = 0.4)");
  const float rfSpan = std::abs(rfCmd.vertices[1].position.x - rfCmd.vertices[0].position.x);
  Check(NearlyEqual(rfSpan, 5.0F, 0.1F), "reduced_flash applies per-layer sizeScale (10 * 0.5 = 5)");

  // Visibility predicate culling (cull x > 200).
  world.ClearActive();
  world.SetReducedFlash(false);
  bp.x = 100.0F;
  bp.explicitCount = 3U;
  static_cast<void>(world.Burst(fx, bp));  // 3 on layer 0 + 3 on layer 1 = 6 visible
  bp.x = 450.0F;
  bp.explicitCount = 4U;
  static_cast<void>(world.Burst(fx, bp));  // 8 culled

  float maxVisibleX = 200.0F;
  world.SetVisibilityPredicate(
      [](void* ud, const float wx, const float /*wy*/, const int /*layer*/) noexcept -> bool {
        return wx <= *static_cast<const float*>(ud);
      },
      &maxVisibleX);
  rq.Clear();
  RenderParticleWorld(world, registry, rq, false);
  int totalVerts = 0;
  for (const auto& key : rq) {
    totalVerts += key.payload.particleBatch.vertexCount;
  }
  CheckEq(totalVerts, 24, "visibilityPredicate culls particles outside permitted region (6 visible = 24 verts)");
  world.SetVisibilityPredicate(nullptr, nullptr);
}

void TestConcurrentEnqueueBurstOverflowAndSerialDeterminism() {
  // 1. Deterministic drop-on-full proof: slots 0..4095 are NEVER overwritten by bursts 4096..4499.
  {
    ParticleWorld world(32U, 4U);
    EmitterLayerDef l = EmitterLayerDef::MakeDefault();
    l.burstCount = 1U;
    l.lifetime = {1.0F, 1.0F};
    const EffectId fx = world.Effects().UpsertEffect("linear_q", MakeSingleLayerEffect(l));

    BurstParams validBp{};
    validBp.x = 100.0F;
    validBp.y = 50.0F;
    for (std::uint32_t i = 0U; i < ParticleWorld::kMaxPendingBursts; ++i) {
      world.EnqueueBurst(fx, validBp);
    }

    BurstParams overflowBp{};
    overflowBp.x = 9999.0F;
    overflowBp.y = 50.0F;
    for (std::uint32_t i = 0U; i < 404U; ++i) {
      world.EnqueueBurst(fx, overflowBp);
    }

    CheckEq(world.DroppedBursts(), 404U, "Linear EnqueueBurst drops exactly 404 overflow bursts past 4096");
    CheckEq(world.DrainPendingBursts(), ParticleWorld::kMaxPendingBursts,
            "DrainPendingBursts spawns all 4096 buffered bursts");

    bool anyOverwritten = false;
    for (const std::uint16_t bIdx : world.ActiveBlocks()) {
      for (std::uint16_t i = 0U; i < world.Headers()[bIdx].count; ++i) {
        if (world.Blocks2D()[bIdx].x[i] > 500.0F) {
          anyOverwritten = true;
        }
      }
    }
    Check(!anyOverwritten, "Drop-on-full staging buffer NEVER overwrites slots 0..4095");
  }

  // 2. Concurrent multi-threaded producer stress (4 threads x 1,125 = 4,500 bursts).
  {
    ParticleWorld world(32U, 4U);
    EmitterLayerDef l = EmitterLayerDef::MakeDefault();
    l.burstCount = 1U;
    l.lifetime = {1.0F, 1.0F};
    const EffectId fx = world.Effects().UpsertEffect("mt_q", MakeSingleLayerEffect(l));

    constexpr int kThreads = 4;
    constexpr int kPerThread = 1125;
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
      workers.emplace_back([&world, fx, t]() {
        for (int i = 0; i < kPerThread; ++i) {
          BurstParams bp{};
          bp.x = static_cast<float>((t * kPerThread) + i);
          bp.y = 75.0F;
          world.EnqueueBurst(fx, bp);
        }
      });
    }
    for (auto& w : workers) {
      w.join();
    }

    CheckEq(world.DroppedBursts(), 404U, "Concurrent 4-thread EnqueueBurst tracks exactly 404 dropped bursts");
    CheckEq(world.DrainPendingBursts(), 4096U, "Concurrent EnqueueBurst drains exactly 4096 bursts cleanly");
  }

  // 3. Deterministic serial parity + SimRandom isolation.
  sim_random::Seed(987654321U);
  const std::uint32_t expectedSimRng = sim_random::NextU32();
  sim_random::Seed(987654321U);

  EmitterLayerDef parLayer = EmitterLayerDef::MakeDefault();
  parLayer.burstCount = 2048U;
  parLayer.lifetime = {1.0F, 1.0F};
  parLayer.speed = {30.0F, 120.0F};
  parLayer.gravityY = 45.0F;
  parLayer.drag = 0.75F;

  ParticleWorld wSerial(16U, 4U);
  ParticleWorld wParallel(16U, 4U);
  wSerial.SetSeed(777U);
  wParallel.SetSeed(777U);
  const EffectId fxS = wSerial.Effects().UpsertEffect("det_par", MakeSingleLayerEffect(parLayer));
  const EffectId fxP = wParallel.Effects().UpsertEffect("det_par", MakeSingleLayerEffect(parLayer));

  BurstParams bp{};
  bp.x = 300.0F;
  bp.y = 300.0F;
  static_cast<void>(wSerial.Burst(fxS, bp));
  static_cast<void>(wParallel.Burst(fxP, bp));

  const bool prevForceSerial = ThreadPool::IsForceSerial();
  ThreadPool::SetForceSerial(true);
  StepWithClocks(wSerial, 0.05F, 0.05F, &ThreadPool::Instance());
  ThreadPool::SetForceSerial(false);
  StepWithClocks(wParallel, 0.05F, 0.05F, &ThreadPool::Instance());
  ThreadPool::SetForceSerial(prevForceSerial);

  CheckEq(wSerial.ActiveParticleCount(), wParallel.ActiveParticleCount(),
          "ForceSerial and parallel stepping keep identical active counts");
  bool allPositionsMatch = (wSerial.ActiveBlocks().size() == wParallel.ActiveBlocks().size());
  for (std::size_t bi = 0U; allPositionsMatch && bi < wSerial.ActiveBlocks().size(); ++bi) {
    const std::uint16_t sb = wSerial.ActiveBlocks()[bi];
    const std::uint16_t pb = wParallel.ActiveBlocks()[bi];
    const std::uint16_t cnt = wSerial.Headers()[sb].count;
    allPositionsMatch = (cnt == wParallel.Headers()[pb].count);
    for (std::uint16_t pi = 0U; allPositionsMatch && pi < cnt; ++pi) {
      allPositionsMatch = NearlyEqual(wSerial.Blocks2D()[sb].x[pi], wParallel.Blocks2D()[pb].x[pi], 1e-5F) &&
                          NearlyEqual(wSerial.Blocks2D()[sb].y[pi], wParallel.Blocks2D()[pb].y[pi], 1e-5F);
    }
  }
  Check(allPositionsMatch,
        "ForceSerial and parallel stepping produce identical deterministic positions across all 2,048 particles");
  CheckEq(sim_random::NextU32(), expectedSimRng, "ParticleWorld v2 isolated PRNG never touches SimRandom");
}

void TestPresetLoaderSandboxSecurity() {
  ParticleWorld world(16U, 8U);

  const auto baselineRes = LoadPresetsFromBuffer(
      world, "baseline.particles.lua", "return { safe_fx = { layers = { { burst_count = 3, lifetime = 0.5 } } } }\n");
  Check(baselineRes.ok && baselineRes.loadedCount == 1U, "Baseline preset parses cleanly before sandbox checks");
  const EffectId baselineId = baselineRes.effectIds[0];

  const auto osRes =
      LoadPresetsFromBuffer(world, "malicious_os.particles.lua", "os.execute('echo pwn')\nreturn { a = {} }\n");
  Check(!osRes.ok && osRes.loadedCount == 0U, "Sandbox rejects os.execute in empty _ENV");

  const auto globalRes =
      LoadPresetsFromBuffer(world, "malicious_global.particles.lua", "local x = require('os')\nreturn { a = {} }\n");
  Check(!globalRes.ok && globalRes.loadedCount == 0U, "Sandbox rejects global require/functions in empty _ENV");

  const std::string fakeBytecode("\x1bLua\x55\x00\x19\x93\r\n\x1a\n", 12U);
  const auto bcRes = LoadPresetsFromBuffer(world, "bytecode.particles.lua", fakeBytecode);
  Check(!bcRes.ok && bcRes.loadedCount == 0U, "Text-only luaL_loadbufferx rejects \\x1bLua bytecode chunks");

  const auto badRetRes = LoadPresetsFromBuffer(world, "bad_ret.particles.lua", "return 12345\n");
  Check(!badRetRes.ok, "Loader rejects non-table return");
  Check(world.Effects().GetEffect(baselineId) != nullptr, "Failed preset loads leave existing valid EffectIds intact");
}

void TestPresetLoaderLosslessRoundTrip() {
  ParticleWorld world(16U, 8U);

  const std::string validPreset = R"lua(
return {
  raise_test = {
    version = 1,
    clock = "sim",
    layers = {
      {
        name = "shockwave",
        quality_min_tier = 1,
        burst_count = 4,
        lifetime = { 0.4, 0.6 },
        shape = { type = "ring", radius = 24.0 },
        speed = { 60.0, 140.0 },
        drag = 2.0,
        gravity = { 0.0, -25.0 },
        attractor_mask = 1,
        render_mode = "ring",
        blend_mode = "blend_premultiplied",
        vertex_color_mode = "shader_data",
        layer = 6,
        size = { 12.0, 18.0 },
        size_curve = { { 0.0, 0.4 }, { 0.5, 1.0 }, { 1.0, 1.1 } },
        color_gradient = {
          { 0.0, { 0.45, 1.0, 0.8, 0.9 } },
          { 1.0, { 0.2, 0.7, 0.55, 0.0 } },
        },
        reduced_flash = {
          count_scale = 0.5,
          alpha_scale = 0.45,
          blend_mode = "blend",
        },
      },
      {
        name = "shards",
        burst_count = 8,
        lifetime = { 0.5, 0.9 },
        shape = { type = "circle", radius = 16.0 },
        speed = { 70.0, 180.0 },
        height_2_5d = {
          z = { 4.0, 10.0 },
          vz = { 110.0, 200.0 },
          gravity_z = -480.0,
          restitution = 0.48,
          ground_friction = 0.72,
          shadow = true,
          shadow_alpha = 0.35,
          shadow_layer = 2,
        },
        render_mode = "quad",
        blend_mode = "blend",
        layer = 3,
        size = { 4.0, 6.0 },
      },
    },
  },
}
)lua";

  const auto validRes = LoadPresetsFromBuffer(world, "valid.particles.lua", validPreset);
  Check(validRes.ok && validRes.loadedCount == 1U && validRes.effectIds.size() == 1U,
        "LoadPresetsFromBuffer parses valid multi-layer .particles.lua preset");
  const EffectId fxA = validRes.effectIds[0];

  const std::string serialized = SerializeEffectToLua(world.Effects(), fxA);
  Check(!serialized.empty(), "SerializeEffectToLua emits canonical Lua text");

  ParticleWorld worldB(16U, 8U);
  const auto rtRes = LoadPresetsFromBuffer(worldB, "roundtrip.particles.lua", serialized);
  Check(rtRes.ok && rtRes.loadedCount == 1U, "Re-parsing serialized .particles.lua succeeds cleanly");
  const EffectId fxB = worldB.Effects().FindEffect("raise_test");
  Check(fxB.IsValid(), "Round-trip preserves effect name lookup");

  const ParticleEffectDef* defA = world.Effects().GetEffect(fxA);
  const ParticleEffectDef* defB = worldB.Effects().GetEffect(fxB);
  Check(defA != nullptr && defB != nullptr && defA->layerCount == defB->layerCount && defA->clock == defB->clock,
        "Round-trip preserves layerCount and EmitterClock");
  if (defA != nullptr && defB != nullptr && defB->layerCount == 2U) {
    const EmitterLayerDef& a0 = defA->layers[0];
    const EmitterLayerDef& b0 = defB->layers[0];
    CheckEq(b0.burstCount, a0.burstCount, "Round-trip preserves burstCount");
    Check(b0.shapeType == a0.shapeType && NearlyEqual(b0.shapeRadius, a0.shapeRadius),
          "Round-trip preserves emission shape and radius");
    Check(b0.renderMode == a0.renderMode && b0.blendMode == a0.blendMode && b0.vertexColorMode == a0.vertexColorMode,
          "Round-trip preserves render/blend/vertex_color modes");
    CheckEq(b0.attractorMask, a0.attractorMask, "Round-trip preserves attractorMask");
    CheckEq(b0.qualityMinTier, a0.qualityMinTier, "Round-trip preserves qualityMinTier");
    Check(NearlyEqual(b0.reducedFlash.alphaScale, a0.reducedFlash.alphaScale) &&
              b0.reducedFlash.hasBlendOverride == a0.reducedFlash.hasBlendOverride &&
              b0.reducedFlash.blendOverride == a0.reducedFlash.blendOverride,
          "Round-trip preserves reduced_flash overrides");
    Check(NearlyEqual(b0.sizeLut.Sample(0.5F), a0.sizeLut.Sample(0.5F), 0.02F) &&
              NearlyEqual(b0.colorLut.Sample(0.5F).g, a0.colorLut.Sample(0.5F).g, 0.02F),
          "Round-trip preserves baked 65-sample size & color LUT curves");

    const EmitterLayerDef& a1 = defA->layers[1];
    const EmitterLayerDef& b1 = defB->layers[1];
    Check(b1.hasHeight == a1.hasHeight && b1.drawShadow == a1.drawShadow && NearlyEqual(b1.gravityZ, a1.gravityZ) &&
              NearlyEqual(b1.restitution, a1.restitution) && b1.shadowLayer == 2 && b1.shadowLayer == a1.shadowLayer,
          "Round-trip preserves 2.5D height, bounce, shadow, and shadow_layer fields");
  }

  const std::string serializedMulti = SerializeEffectsToLua(worldB.Effects(), {fxB});
  CheckEq(serializedMulti, serialized, "Canonical serializer is deterministic across round-trip passes");
}

void TestParticleEffectHotReloadPreservesLiveHandles() {
  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "oct_particle_hot_reload_test";
  std::error_code ec;
  std::filesystem::remove_all(tmpDir, ec);
  std::filesystem::create_directories(tmpDir, ec);
  const std::filesystem::path presetPath = tmpDir / "live_edit.particles.lua";

  WriteTextFile(presetPath, R"lua(
return {
  hot_fx = {
    version = 1,
    clock = "sim",
    layers = {
      {
        name = "motes",
        burst_count = 4,
        emission_rate = 60.0,
        lifetime = { 1.0, 1.0 },
        size = { 4.0, 4.0 },
        color_gradient = {
          { 0.0, { 1.0, 0.0, 0.0, 1.0 } },
          { 1.0, { 1.0, 0.0, 0.0, 0.5 } },
        },
      },
    },
  },
}
)lua");

  ParticleWorld world(8U, 2U);
  const auto loadRes = LoadPresetsFromFile(world, nullptr, presetPath.string());
  Check(loadRes.ok && loadRes.loadedCount == 1U, "LoadPresetsFromFile loads initial .particles.lua from disk");
  const EffectId fxId = world.Effects().FindEffect("hot_fx");
  const std::uint32_t genBefore = world.Effects().GetEffect(fxId)->generation;

  ParticleEffectHotReload hotReload;
  hotReload.WatchFile(presetPath.string(), /*sceneScoped=*/true);

  SpawnParams sp{};
  sp.x = 100.0F;
  sp.y = 100.0F;
  sp.autoBurst = true;
  const ParticleHandle handle = world.Spawn(fxId, sp);
  StepWithClocks(world, 1.0F / 60.0F, 1.0F / 60.0F, nullptr);
  Check(world.IsAlive(handle) && world.ActiveParticleCount() > 0U, "Live emitter handle active prior to hot reload");

  // Rewrite file with updated blue color & larger size, and advance mtime deterministically.
  const auto oldMtime = std::filesystem::last_write_time(presetPath, ec);
  WriteTextFile(presetPath, R"lua(
return {
  hot_fx = {
    version = 1,
    clock = "sim",
    layers = {
      {
        name = "motes",
        burst_count = 4,
        emission_rate = 60.0,
        lifetime = { 1.0, 1.0 },
        size = { 12.0, 12.0 },
        color_gradient = {
          { 0.0, { 0.0, 0.2, 1.0, 1.0 } },
          { 1.0, { 0.0, 0.2, 1.0, 0.5 } },
        },
      },
    },
  },
}
)lua");
  std::filesystem::last_write_time(presetPath, oldMtime + std::chrono::seconds(5), ec);

  const std::uint32_t reloaded = hotReload.PollNow(world, nullptr);
  Check(reloaded >= 1U, "ParticleEffectHotReload::PollNow detects mtime edit and reloads preset");
  Check(world.Effects().FindEffect("hot_fx") == fxId, "Hot reload preserves stable EffectId in-place");
  Check(world.Effects().GetEffect(fxId)->generation > genBefore, "Hot reload bumps effect definition generation");
  Check(world.IsAlive(handle), "Hot reload preserves live ParticleHandle without interrupting emitter");
  Check(NearlyEqual(world.Effects().GetEffect(fxId)->layers[0].colorLut.Sample(0.0F).b, 1.0F, 0.02F),
        "Hot reload immediately updates baked 65-sample color LUT");

  // Verify Tick, UnwatchSceneScoped, and Clear operate cleanly without crashing.
  CheckEq(hotReload.Tick(world, nullptr, 0.5F, 0.25F), 0U, "Tick with unchanged mtime reloads 0 files");
  hotReload.UnwatchSceneScoped();
  hotReload.Clear();

  std::filesystem::remove_all(tmpDir, ec);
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
  registry.ValidateInvariants();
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

void TestLuaCameraAndReplayBindings() {
  Registry registry;
  const auto tmpSaveDir = std::filesystem::temp_directory_path() / "octarine_camera_replay_lua_test";
  std::error_code ec;
  std::filesystem::remove_all(tmpSaveDir, ec);
  std::filesystem::create_directories(tmpSaveDir, ec);

  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::table);
  MinimalLuaBindingContext ctx(&registry, tmpSaveDir.string());
  LuaModuleBinding<CameraAndReplayModule>::install(lua, ctx);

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

  Check(std::abs(registry.Get<CameraShakeState>().GetShakeScale() - 0.25f) < 0.001f,
        "Lua camera.set_shake_scale updates CameraShakeState");
  std::filesystem::remove_all(tmpSaveDir, ec);
}

void TestLuaParticlesV2Bindings() {
  Registry registry;
  SetupCameraAndConfig(registry);
  registry.Set<ParticleWorld>(ParticleWorld(32U, 8U));
  registry.Set<RenderQueue>(RenderQueue(256U));

  const auto tmpVfxDir = std::filesystem::temp_directory_path() / "octarine_particle_lua_v2_dir";
  std::error_code ec;
  std::filesystem::remove_all(tmpVfxDir, ec);
  std::filesystem::create_directories(tmpVfxDir, ec);

  WriteTextFile(tmpVfxDir / "disk_fx.particles.lua",
                "return { from_disk = { version = 1, layers = { { name = 'burst', burst_count = 7, lifetime = { 0.5, "
                "0.5 }, size = { 4.0, 4.0 } } } } }\n");

  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::table);
  MinimalLuaBindingContext ctx(&registry);
  LuaModuleBinding<ParticlesModule>::install(lua, ctx);
  LuaBinding<ParticleEmitterAttachment>::bindUsertype(lua);

  lua["vfx_file"] = (tmpVfxDir / "disk_fx.particles.lua").string();
  lua["vfx_dir"] = tmpVfxDir.string();

  const Entity e = registry.CreateEntity();
  registry.AddComponent(e, PositionComponent{glm::vec2(50.0F, 80.0F)});
  lua["test_entity"] = e;

  lua.script(R"(
    particles.set_seed(12345)
    assert(particles.capacity() >= 8192)
    local def_id = particles.define("lua_spark", {
      version = 1, clock = "sim",
      layers = {{ name = "core", burst_count = 10, emission_rate = 30.0, lifetime = { 0.8, 0.8 },
                  speed = { 20.0, 40.0 }, size = { 4.0, 6.0 }, blend_mode = "add",
                  reduced_flash = { count_scale = 0.5, alpha_scale = 0.5, blend_mode = "blend" } }},
    })
    local fx_id = particles.id("lua_spark")
    assert(def_id == fx_id and fx_id > 0)

    assert(particles.burst("lua_spark", 100, 120, { count_scale = 1.0, scale = 1.0 }) == 10)
    assert(particles.burst_simple(fx_id, 140, 160, 1.0, 1.0) == 10)
    assert(particles.active_count() == 20)

    particles.set_reduced_flash(true)
    assert(particles.burst_simple(fx_id, 140, 160, 1.0, 1.0) == 5)
    particles.set_reduced_flash(false)
    particles.set_budget_scale(0.5)
    assert(particles.burst_simple(fx_id, 140, 160, 1.0, 1.0) == 5)
    particles.set_budget_scale(1.0)
    particles.set_quality_tier(2)
    particles.set_max_active(8192)

    particles.clear()
    assert(particles.active_count() == 0)

    local attr = particles.add_attractor(250, 250, { strength = 150, radius = 300, channel_mask = 1 })
    assert(attr:is_valid() and particles.update_attractor(attr, 260, 260, { strength = 200 }))

    local h = particles.spawn("lua_spark", 200, 220)
    assert(h:is_alive() and particles.emitter_count() >= 1)
    h:set_pos(210, 230)
    h:set_offset(2, -2)
    h:set_tint(0.8, 0.9, 1.0, 0.75)
    h:set_intensity(1.2)
    h:set_scale(1.5)
    h:set_rate_scale(1.25)
    h:set_rotation(0.25)
    h:set_attractor(attr)
    h:pause()
    h:resume()
    h:burst(1.0)
    assert(particles.active_count() > 0)
    h:kill()
    assert(not h:is_alive() and particles.remove_attractor(attr))

    local att_h = particles.attach(test_entity, "lua_spark", 4.0, -4.0)
    assert(att_h:is_alive())
    att_h:stop()

    local ok_f, cnt_f = particles.load_effects(vfx_file)
    assert(ok_f and cnt_f == 1 and particles.id("from_disk") > 0)
    local ok_d, cnt_d = particles.load_dir(vfx_dir)
    assert(ok_d and cnt_d == 1 and particles.burst("from_disk", 60, 60) == 7)
  )");

  Check(registry.HasComponent<ParticleEmitterAttachment>(e),
        "Lua particles.attach adds ParticleEmitterAttachment ECS component");
  const auto& att = registry.GetComponent<ParticleEmitterAttachment>(e);
  Check(NearlyEqual(att.offsetX, 4.0F) && NearlyEqual(att.offsetY, -4.0F),
        "Lua particles.attach preserves attachment offsets");

  ParticleSimulationSystem simSys;
  RenderParticleSystem renderSys;
  ContextFacade simCtx(&registry, 1.0F / 60.0F, nullptr, nullptr);
  simSys(simCtx);
  renderSys(simCtx);
  registry.ValidateInvariants();

  std::filesystem::remove_all(tmpVfxDir, ec);
}

void TestPresetLoaderHardeningAndErrorPaths() {
  ParticleWorld world(16U, 4U);

  // 1. Sandbox CPU instruction budget & memory budget reject DoS payloads
  const auto loopRes = LoadPresetsFromBuffer(world, "inf_loop.particles.lua", "while true do end\nreturn {}\n");
  Check(!loopRes.ok && loopRes.error.find("instruction") != std::string::npos,
        "Sandbox aborts infinite loop via instruction budget");

  const auto memRes = LoadPresetsFromBuffer(world, "mem_bomb.particles.lua",
                                            "local s = 'aaaaaaaa'\nfor i = 1, 24 do s = s .. s end\nreturn {}\n");
  Check(!memRes.ok, "Sandbox aborts memory bomb via bounded allocator");

  // 2. Multi-effect key collision (effects named 'burst', 'color', 'shape') + solo/mute enabled preservation
  const std::string collidingLua = R"lua(
return {
  burst = {
    version = 1,
    clock = "unscaled",
    layers = {
      {
        name = "m1",
        enabled = true,
        mute = true,
        burst_count = 4,
        lifetime = { 0.4, 0.6 },
        size = 5.0,
        color = { 1.0, 0.5, 0.25, 1.0 },
        shape = { type = "ring", radius = 20, inner_radius = 10, emit_outward = true },
        gravity = { x = 0, y = 40 },
        speed_curve = { { 0, 1 }, { 1, 0.2 } },
        speed_interp = "step",
        rot_curve = { { 0, 1 }, { 1, -1 } },
        rot_interp = "linear",
        flipbook = { cols = 2, rows = 2, fps = 12, loop = false, random_start = true },
        reduced_flash = { count_scale = 0.5, alpha_scale = 0.5, size_scale = 0.8, blend_mode = "premultiplied", disable_layer = false },
      },
    },
  },
  ["123-non-ident"] = {
    burst_count = 3,
    lifetime = 0.5,
    shape = "box",
    size = { 3, 6 },
    render_mode = "stretched",
    vertex_color_mode = "shader_data",
    blend_mode = "add",
    min_stretch = 1.0,
    max_stretch = 4.0,
    shader_speed_ref = 150.0,
    snap_to_pixel = true,
    fixed = true,
    align_to_velocity = true,
    solo = false,
  },
}
)lua";
  const auto colRes = LoadPresetsFromBuffer(world, "collide.particles.lua", collidingLua);
  Check(colRes.ok && colRes.loadedCount == 2U, "Multi-effect file with effect named 'burst' parses cleanly");
  const EffectId burstFxId = world.Effects().FindEffect("burst");
  Check(burstFxId.IsValid() && world.Effects().GetEffect(burstFxId)->layers[0].enabled,
        "Muted layer preserves authored enabled=true");
  const std::string serialized = SerializeEffectsToLua(world.Effects(), colRes.effectIds);
  Check(serialized.find("enabled = false") == std::string::npos,
        "Serialized muted layer does not overwrite authored enabled=true with false");
  ParticleWorld rtWorld(16U, 4U);
  const auto rtRes = LoadPresetsFromBuffer(rtWorld, "rt.particles.lua", serialized);
  Check(rtRes.ok && rtRes.loadedCount == 2U && rtWorld.Effects().FindEffect("burst").IsValid() &&
            rtWorld.Effects().FindEffect("123-non-ident").IsValid(),
        "Serialized colliding and non-identifier effect names round-trip cleanly");

  // 3. Flat single-effect root + parser validation error paths (overflow, bad types, unknown keys, range inversions)
  const auto flatRes = LoadPresetsFromBuffer(world, "single_flat.particles.lua",
                                             "return { name = 'flat_one', burst = 5, rate = 10, lifetime = 0.5, size = "
                                             "4, shape = 'cone', color = {1,0,0,1} }\n");
  Check(flatRes.ok && world.Effects().FindEffect("flat_one").IsValid(), "Flat single-effect root parses cleanly");

  const std::vector<std::string> badPayloads = {
      "return 42\n",
      "return { a = { version = 2, layers = {{ lifetime = 1 }} } }\n",
      "return { a = { clock = 'bogus', layers = {{ lifetime = 1 }} } }\n",
      "return { a = { name = 123, layers = {{ lifetime = 1 }} } }\n",
      "return { a = { unknown_hdr = 1, layers = {{ lifetime = 1 }} } }\n",
      "return { a = { layers = {} } }\n",
      "return { a = { layers = { 123 } } }\n",
      "return { a = { layers = { { lifetime = 1e308 } } } }\n",
      "return { a = { layers = { { lifetime = -1 } } } }\n",
      "return { a = { layers = { { lifetime = { 2, 1 } } } } }\n",
      "return { a = { layers = { { shape = { type = 'ring', radius = 5, inner_radius = 10 } } } } }\n",
      "return { a = { layers = { { shape = { bad_key = 1 } } } } }\n",
      "return { a = { layers = { { shape = 123 } } } }\n",
      "return { a = { layers = { { shape = 'pentagon' } } } }\n",
      "return { a = { layers = { { min_stretch = 5, max_stretch = 2 } } } }\n",
      "return { a = { layers = { { blend_mode = 'neon' } } } }\n",
      "return { a = { layers = { { render_mode = 'voxel' } } } }\n",
      "return { a = { layers = { { vertex_color_mode = 'hsv' } } } }\n",
      "return { a = { layers = { { size_interp = 'cubic' } } } }\n",
      "return { a = { layers = { { gravity = { 1 } } } } }\n",
      "return { a = { layers = { { color = { 1, 2 } } } } }\n",
      "return { a = { layers = { { color_gradient = { { 2.0, {1,1,1,1} } } } } } }\n",
      "return { a = { layers = { { size_curve = { { -0.5, 1.0 } } } } } }\n",
      "return { a = { layers = { { height_2_5d = { bad_h = 1 } } } } }\n",
      "return { a = { layers = { { height_2_5d = { shadow_layer = -2 } } } } }\n",
      "return { a = { layers = { { height_2_5d = { shadow_layer = 'ground' } } } } }\n",
      "return { a = { layers = { { reduced_flash = { bad_rf = 1 } } } } }\n",
      "return { a = { layers = { { flipbook = { bad_fb = 1 } } } } }\n",
      "return { a = { layers = { { unknown_layer_field = 1 } } } }\n",
      "return { [1] = { layers = {{ lifetime = 1 }} } }\n",
      "return { a = 123 }\n",
  };
  for (std::size_t i = 0U; i < badPayloads.size(); ++i) {
    const auto bad = LoadPresetsFromBuffer(world, "bad_" + std::to_string(i) + ".particles.lua", badPayloads[i]);
    Check(!bad.ok, "Invalid preset payload rejected cleanly");
  }

  // 4. Path sandboxing rejects traversal, NUL bytes, and absolute escape outside AssetManager base path
  const auto rootDir = std::filesystem::temp_directory_path() / "octarine_preset_sandbox_root";
  std::error_code ec;
  std::filesystem::remove_all(rootDir, ec);
  std::filesystem::create_directories(rootDir, ec);
  WriteTextFile(rootDir / "config.ini", "Title=SandboxTest\nStartupScript=main.lua\n");
  GameConfig sandboxCfg;
  Check(sandboxCfg.LoadConfigFromFile(rootDir.string()), "Loaded sandbox GameConfig from temp root");
  AssetManager sandboxAm;
  sandboxAm.LoadGameConfig(sandboxCfg);
  Check(!LoadPresetsFromFile(world, &sandboxAm, "../escape.particles.lua").ok,
        "ResolvePresetPath rejects relative .. traversal");
  Check(!LoadPresetsFromFile(world, &sandboxAm, "/etc/hosts").ok,
        "ResolvePresetPath rejects absolute path outside project root");
  Check(!LoadPresetsFromFile(world, &sandboxAm, std::string_view("a\0b.particles.lua", 17)).ok,
        "ResolvePresetPath rejects embedded NUL bytes");
  Check(!LoadPresetsFromDir(world, &sandboxAm, "../outside").ok, "LoadPresetsFromDir rejects .. traversal");
  std::filesystem::remove_all(rootDir, ec);
}

void TestLuaBindingsHardeningAndHotReload() {
  Registry registry;
  SetupCameraAndConfig(registry);
  auto& world = registry.Set<ParticleWorld>(ParticleWorld(16U, 4U));
  registry.Set<RenderQueue>(RenderQueue(128U));

  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::table);
  MinimalLuaBindingContext ctx(&registry);
  LuaBinding<ParticleEmitterAttachment>::bindUsertype(lua);
  LuaModuleBinding<ParticlesModule>::install(lua, ctx);

  const Entity e = registry.CreateEntity();
  registry.AddComponent(e, PositionComponent{glm::vec2(50.0F, 60.0F)});
  lua["ent"] = e;

  lua.script(R"(
    local id = particles.define("safe_fx", {
      layers = {{ burst_count = 4, lifetime = 0.5, size = 4 }},
    })
    assert(id > 0)
    -- NaN / Inf / negative counts must never wrap or crash
    assert(particles.burst("safe_fx", 0/0, 10) == 0)
    assert(particles.burst("safe_fx", 10, 10, { count = -5, count_scale = 0/0, scale = 1/0, angle = 0/0 }) == 4)
    assert(particles.burst_simple(id, 10, 10, 0/0, 1/0) == 0)
    local bad_sp = particles.spawn("safe_fx", 0/0, 10)
    assert(not bad_sp:is_valid())
    -- attach with unknown effect must not corrupt entity with broken component
    local bad_att = particles.attach(ent, "does_not_exist")
    assert(not bad_att:is_valid())

    local h = particles.spawn("safe_fx", 10, 20, {
      offset_x = 1, offset_y = 2, angle = 0.5, scale = 1.5, rate_scale = 1.0, intensity = 1.0,
      duration = 2.0, radius_override = 10.0, layer = 4, clip_id = 1, fixed = true,
      tint = { 255, 128, 64, 255 }, auto_burst = false, paused = false, owner = ent,
    })
    assert(h:is_valid() and h:is_alive())
    h:set_pos(0/0, 20)
    h:set_offset(0/0, 2)
    h:set_tint({ r = 0.5, g = 0.4, b = 0.3, a = 0.9 })
    h:set_tint(255, 128, 0, 255)
    h:set_attractor_entity(ent)
    assert(h:burst(0/0) == 0)
    h:kill()

    -- speed_scale option in particles.burst scales initial velocity independently of scale
    local spd_id = particles.define("spd_lua_fx", {
      layers = {{ burst_count = 1, lifetime = 1.0, speed = 100, angle = 0, size = 8 }},
    })
    assert(spd_id > 0)
    particles.clear()
    assert(particles.burst(spd_id, 50, 60, { scale = 1.0, speed_scale = 2.5 }) == 1)
  )");
  CheckEq(world.ActiveParticleCount(), 1U, "Lua particles.burst with speed_scale spawns 1 particle");
  if (!world.ActiveBlocks().empty()) {
    const std::uint16_t b = world.ActiveBlocks()[0];
    Check(NearlyEqual(world.Blocks2D()[b].vx[0], 250.0F) && NearlyEqual(world.Headers()[b].scale, 1.0F),
          "Lua particles.burst speed_scale multiplies initial velocity without altering size scale");
  }
  world.ClearActive();
  Check(!registry.HasComponent<ParticleEmitterAttachment>(e),
        "Lua particles.attach with unknown effect leaves entity clean");

  // Exercise ParticleEmitterAttachment::fromLua and usertype properties
  const sol::table attTbl = lua.create_table_with("effect", "safe_fx", "offset_x", 3.0F, "offset_y", -2.0F, "enabled",
                                                  true, "auto_play", false, "stop_on_destroy", true);
  ParticleEmitterAttachment parsed = LuaBinding<ParticleEmitterAttachment>::fromLua(attTbl);
  Check(parsed.effectId.IsValid() && parsed.StopOnDestroy() && !parsed.AutoPlay() && parsed.Enabled(),
        "ParticleEmitterAttachment::fromLua parses effect name and flags");
  registry.AddComponent(e, parsed);
  lua["att"] = &registry.GetComponent<ParticleEmitterAttachment>(e);
  lua.script(R"(
    assert(att.effect == "safe_fx")
    assert(att.effect_id > 0)
    assert(att.stop_on_destroy == true)
    att.stop_on_destroy = false
    att.enabled = false
    att.auto_play = true
    att.effect = "safe_fx"
    att.effect_id = att.effect_id
  )");

#ifndef OCTARINE_SHIPPED
  // HotReload: watching a non-existent file must not poison future WatchFile once created
  const auto tmpDir = std::filesystem::temp_directory_path() / "octarine_hr_missing_test";
  std::error_code ec;
  std::filesystem::remove_all(tmpDir, ec);
  std::filesystem::create_directories(tmpDir, ec);
  const auto missingFile = tmpDir / "later.particles.lua";

  octarine::particles::ParticleEffectHotReload hr;
  hr.WatchFile(missingFile.string(), true);
  WriteTextFile(missingFile, "return { later_fx = { layers = { { burst_count = 2, lifetime = 0.5 } } } }\n");
  hr.WatchFile(missingFile.string(), true);
  const auto t0 = std::filesystem::last_write_time(missingFile, ec);
  WriteTextFile(missingFile, "return { later_fx = { layers = { { burst_count = 5, lifetime = 0.5 } } } }\n");
  std::filesystem::last_write_time(missingFile, t0 + std::chrono::seconds(5), ec);
  CheckEq(hr.PollNow(world, nullptr), 1U, "WatchFile tracks file created after initial missing-file WatchFile");

  hr.UnwatchSceneScoped();
  WriteTextFile(missingFile, "return { later_fx = { layers = { { burst_count = 9, lifetime = 0.5 } } } }\n");
  std::filesystem::last_write_time(missingFile, t0 + std::chrono::seconds(10), ec);
  CheckEq(hr.PollNow(world, nullptr), 0U, "UnwatchSceneScoped stops polling scene-scoped watches");

  hr.WatchFile(missingFile.string(), false);
  hr.SuppressNextReload(missingFile.string().c_str());
  hr.SuppressNextReload(missingFile.string());
  hr.Clear();
  CheckEq(hr.Tick(world, nullptr, 0.5F, 0.1F), 0U, "Clear stops all hot-reload watches");
  std::filesystem::remove_all(tmpDir, ec);
#endif
  registry.ValidateInvariants();
}

}  // namespace

OCTARINE_TEST_SUITE(ParticleSystemTest) {
  TestBlockArenaCompactionReuseAndVertexCap();
  TestBakedLutsLinearSteppedAndClamping();
  TestAllSixEmissionShapes();
  TestHeight25DBounceSettleAndShadows();
  TestStretchedSnapAndFlipbook();
  TestShaderDataFallbackAndPointAttractor();
  TestClockContract144HzVs60HzAndPauseFreeze();
  TestPoliciesReducedFlashQualityTierAndVisibility();
  TestConcurrentEnqueueBurstOverflowAndSerialDeterminism();
  TestPresetLoaderSandboxSecurity();
  TestPresetLoaderLosslessRoundTrip();
  TestParticleEffectHotReloadPreservesLiveHandles();
  TestCameraTraumaDecayAndShakeScaleSuppression();
  TestLuaCameraAndReplayBindings();
  TestLuaParticlesV2Bindings();
  TestPresetLoaderHardeningAndErrorPaths();
  TestLuaBindingsHardeningAndHotReload();
  return octarine::test::ReportSummary("ParticleSystemTest");
}
