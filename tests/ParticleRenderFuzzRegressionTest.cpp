// Deterministic regression tests for ParticleWorldRender pure-CPU staging and bugs discovered by fuzz_particle_render.
// Every finding corresponds to a minimized libFuzzer / ASan / UBSan / invariant violation.

#include <SDL3/SDL.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

#include "Components/CameraComponents.h"
#include "ECS/Registry.h"
#include "Game/GameConfig.h"
#include "Renderer/RenderQueue.h"
#include "Systems/Particles/ParticleEffectDef.h"
#include "Systems/Particles/ParticleTypes.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/Particles/ParticleWorldRender.h"
#include "TestHarness.h"

namespace {

using octarine::BlendMode;
using octarine::particles::BuildParticleRenderStaging;
using octarine::particles::BuildParticleVertices;
using octarine::particles::BurstParams;
using octarine::particles::EffectId;
using octarine::particles::EmitterLayerDef;
using octarine::particles::ParticleEffectDef;
using octarine::particles::ParticleLayerYSort;
using octarine::particles::ParticleRenderMode;
using octarine::particles::ParticleRenderOptions;
using octarine::particles::ParticleRenderStaging;
using octarine::particles::ParticleRenderViewport;
using octarine::particles::ParticleStagingStats;
using octarine::particles::ParticleWorld;
using octarine::particles::RenderParticleWorld;
using octarine::particles::StagedParticleBatch;
using octarine::particles::SubmitStagedParticleBatches;
using octarine::particles::UvRect;
using octarine::particles::VertexColorMode;
using octarine::test::Check;
using octarine::test::CheckEq;

ParticleEffectDef MakeSingleLayer(const EmitterLayerDef& layer) {
  ParticleEffectDef def = ParticleEffectDef::MakeDefault();
  def.layerCount = 1U;
  def.layers[0] = layer;
  return def;
}

bool AllStagedVerticesFiniteAndValid(const ParticleRenderStaging& staging) {
  if (staging.vertexCount > staging.vertices.size() || (staging.vertexCount % 4U) != 0U) {
    return false;
  }
  for (std::size_t i = 0U; i < staging.vertexCount; ++i) {
    const SDL_Vertex& v = staging.vertices[i];
    if (!std::isfinite(v.position.x) || !std::isfinite(v.position.y)) {
      return false;
    }
    if (!std::isfinite(v.color.r) || !std::isfinite(v.color.g) || !std::isfinite(v.color.b) ||
        !std::isfinite(v.color.a)) {
      return false;
    }
    if (v.color.r < 0.0F || v.color.r > 1.0F || v.color.g < 0.0F || v.color.g > 1.0F || v.color.b < 0.0F ||
        v.color.b > 1.0F || v.color.a < 0.0F || v.color.a > 1.0F) {
      return false;
    }
    if (!std::isfinite(v.tex_coord.x) || !std::isfinite(v.tex_coord.y)) {
      return false;
    }
  }
  return true;
}

void TestStagingVsWrapperByteParity() {
  Registry registry;
  GameConfig cfg;
  cfg.windowWidth = 1280;
  cfg.windowHeight = 720;
  registry.Set<GameConfig>(cfg);
  CameraComponent cam{};
  cam.viewport = {100.0F, 50.0F, 1280.0F, 720.0F};
  cam.zoom = 1.5F;
  registry.Set<CameraComponent>(cam);

  ParticleWorld world(16U, 8U);
  world.SetSeed(1337U);

  ParticleEffectDef def = ParticleEffectDef::MakeDefault();
  def.layerCount = 4U;

  // Layer 0: rotated quad with 2.5D inline shadow
  def.layers[0] = EmitterLayerDef::MakeDefault();
  def.layers[0].renderMode = ParticleRenderMode::Quad;
  def.layers[0].size = {12.0F, 12.0F};
  def.layers[0].initialRot = {0.75F, 0.75F};
  def.layers[0].hasHeight = true;
  def.layers[0].drawShadow = true;
  def.layers[0].initialZ = {16.0F, 16.0F};
  def.layers[0].layer = 2;

  // Layer 1: velocity-stretched additive spark with split shadow layer
  def.layers[1] = EmitterLayerDef::MakeDefault();
  def.layers[1].renderMode = ParticleRenderMode::Stretched;
  def.layers[1].blendMode = BlendMode::Add;
  def.layers[1].speed = {220.0F, 220.0F};
  def.layers[1].hasHeight = true;
  def.layers[1].drawShadow = true;
  def.layers[1].layer = 4;
  def.layers[1].shadowLayer = 1;

  // Layer 2: untextured hollow ring (16 segments = 64 verts)
  def.layers[2] = EmitterLayerDef::MakeDefault();
  def.layers[2].renderMode = ParticleRenderMode::Ring;
  def.layers[2].size = {36.0F, 36.0F};
  def.layers[2].snapToPixel = true;
  def.layers[2].layer = 5;

  // Layer 3: GPU ShaderData ring quad
  def.layers[3] = EmitterLayerDef::MakeDefault();
  def.layers[3].renderMode = ParticleRenderMode::Ring;
  def.layers[3].vertexColorMode = VertexColorMode::ShaderData;
  def.layers[3].materialId = 3U;
  def.layers[3].speed = {150.0F, 150.0F};
  def.layers[3].layer = 6;

  const EffectId fx = world.Effects().UpsertEffect("parity_fx", def);
  BurstParams bp{};
  bp.x = 500.0F;
  bp.y = 350.0F;
  bp.explicitCount = 6U;
  static_cast<void>(world.Burst(fx, bp));

  RenderQueue rqWrapper(64U);
  rqWrapper.SetLayerYSort(5U, false);
  RenderQueue rqStaged(64U);
  rqStaged.SetLayerYSort(5U, false);

  RenderParticleWorld(world, registry, rqWrapper, /*rendererIsGpu=*/true);

  ParticleRenderOptions opts{};
  opts.viewport = ParticleRenderViewport{cam.viewport, cam.zoom, 1280.0F, 720.0F};
  opts.rendererIsGpu = true;
  opts.layerYSortFn = [](const void* ud, const std::uint32_t layer) noexcept -> ParticleLayerYSort {
    const auto cfgY = static_cast<const RenderQueue*>(ud)->GetLayerYSort(layer);
    return ParticleLayerYSort{cfgY.enabled, cfgY.bandPx};
  };
  opts.layerYSortUserData = &rqStaged;

  ParticleRenderStaging staging{};
  staging.ResetCapacity(4096U);
  BuildParticleRenderStaging(world, opts, staging);
  Check(AllStagedVerticesFiniteAndValid(staging), "Pure-CPU staging emits valid finite vertices");

  const std::uint32_t submitted = SubmitStagedParticleBatches(staging, rqStaged);
  CheckEq(submitted, static_cast<std::uint32_t>(staging.batches.size()), "All staged batches submitted");
  CheckEq(rqStaged.Size(), rqWrapper.Size(), "Staging submit matches RenderParticleWorld batch count");

  auto itA = rqStaged.begin();
  auto itB = rqWrapper.begin();
  for (; itA != rqStaged.end(); ++itA, ++itB) {
    CheckEq(itA->sortKey, itB->sortKey, "Staged RenderKey sortKey matches wrapper byte-for-byte");
    const auto& pa = itA->payload.particleBatch;
    const auto& pb = itB->payload.particleBatch;
    CheckEq(pa.vertexCount, pb.vertexCount, "Staged batch vertexCount matches wrapper");
    CheckEq(pa.indexCount, pb.indexCount, "Staged batch indexCount matches wrapper");
    CheckEq(pa.blendMode, pb.blendMode, "Staged batch blendMode matches wrapper");
    CheckEq(pa.indices, pb.indices, "Staged batch index pointer matches SharedQuadIndices");
    CheckEq(std::memcmp(pa.vertices, pb.vertices, static_cast<std::size_t>(pa.vertexCount) * sizeof(SDL_Vertex)), 0,
            "Staged SDL_Vertex output is byte-for-byte identical to RenderParticleWorld");
  }
}

void TestAdversarialNonFiniteColorAndAlpha() {
  constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
  constexpr float kInf = std::numeric_limits<float>::infinity();

  ParticleWorld world(8U, 4U);
  EmitterLayerDef layer = EmitterLayerDef::MakeDefault();
  layer.size = {16.0F, 16.0F};
  layer.hasHeight = true;
  layer.drawShadow = true;
  layer.shadowAlpha = kNaN;
  layer.vertexColorMode = VertexColorMode::ShaderData;
  layer.materialId = 2U;
  layer.shaderSpeedRef = kInf;
  layer.colorLut.FillConstant(SDL_FColor{kNaN, kInf, -kInf, 1.0F});
  const EffectId fx = world.Effects().UpsertEffect("bad_color", MakeSingleLayer(layer));

  BurstParams bp{};
  bp.x = 300.0F;
  bp.y = 300.0F;
  bp.explicitCount = 2U;
  static_cast<void>(world.Burst(fx, bp));

  // Inject NaN alpha on particle 0 (via tint) and huge velocity + NaN t on particle 1.
  const std::uint16_t bIdx = world.ActiveBlocks()[0];
  world.Headers()[bIdx].tint = SDL_FColor{kNaN, 1.0F, 1.0F, 1.0F};
  world.Blocks2D()[bIdx].vx[0] = 1e20F;
  world.Blocks2D()[bIdx].vy[0] = 1e20F;
  world.Blocks2D()[bIdx].t[0] = kNaN;

  ParticleRenderOptions opts{};
  opts.rendererIsGpu = true;
  ParticleRenderStaging staging{};
  staging.ResetCapacity(256U);
  BuildParticleRenderStaging(world, opts, staging);
  Check(AllStagedVerticesFiniteAndValid(staging),
        "ShaderData mode with NaN t, huge velocity, +Inf shaderSpeedRef, and NaN shadowAlpha emits finite colors");

  // NaN tint alpha must cull particles rather than bypassing alpha <= kMinAlpha.
  world.Headers()[bIdx].tint.a = kNaN;
  BuildParticleRenderStaging(world, opts, staging);
  CheckEq(staging.vertexCount, std::size_t{0U}, "NaN alpha culls particle instead of emitting NaN vertices");
}

void TestAdversarialNonFinitePositionsStretchedAndRing() {
  constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
  constexpr float kInf = std::numeric_limits<float>::infinity();

  ParticleWorld world(8U, 4U);
  ParticleRenderStaging staging{};
  staging.ResetCapacity(512U);

  // 1. Stretched mode with finite stretch bounds and vx = 1e20F (vx*vx overflows float to +Inf) / Inf / NaN velocities.
  EmitterLayerDef stretched = EmitterLayerDef::MakeDefault();
  stretched.renderMode = ParticleRenderMode::Stretched;
  stretched.size = {10.0F, 10.0F};
  stretched.minStretch = 1.0F;
  stretched.maxStretch = 8.0F;
  stretched.stretchScale = 0.05F;
  const EffectId fxStretch = world.Effects().UpsertEffect("bad_stretch", MakeSingleLayer(stretched));
  BurstParams bp{};
  bp.x = 400.0F;
  bp.y = 300.0F;
  bp.explicitCount = 2U;
  static_cast<void>(world.Burst(fxStretch, bp));
  const std::uint16_t bStretch = world.ActiveBlocks()[0];
  world.Blocks2D()[bStretch].vx[0] = 1e20F;
  world.Blocks2D()[bStretch].vy[0] = 1e20F;
  world.Blocks2D()[bStretch].vx[1] = kInf;
  world.Blocks2D()[bStretch].vy[1] = kNaN;

  ParticleRenderOptions opts{};
  BuildParticleRenderStaging(world, opts, staging);
  Check(AllStagedVerticesFiniteAndValid(staging),
        "Stretched particles with 1e20F/Inf/NaN velocities emit finite vertices");
  CheckEq(staging.vertexCount, std::size_t{8U}, "Both stretched particles survive with sanitized finite axes");

  // 1b. Non-finite stretch layer params cull cleanly without emitting non-finite vertices.
  world.Effects().GetEffectMutable(fxStretch)->layers[0].minStretch = kNaN;
  world.Effects().GetEffectMutable(fxStretch)->layers[0].maxStretch = kInf;
  world.Effects().GetEffectMutable(fxStretch)->layers[0].stretchScale = kNaN;
  BuildParticleRenderStaging(world, opts, staging);
  Check(AllStagedVerticesFiniteAndValid(staging),
        "Non-finite stretch layer params produce only finite vertices (culled cleanly)");

  // 2. Hollow ring with +Inf / NaN rotation and huge zoom overflow.
  world.ClearActive();
  EmitterLayerDef ring = EmitterLayerDef::MakeDefault();
  ring.renderMode = ParticleRenderMode::Ring;
  ring.size = {20.0F, 20.0F};
  const EffectId fxRing = world.Effects().UpsertEffect("bad_ring", MakeSingleLayer(ring));
  static_cast<void>(world.Burst(fxRing, bp));
  const std::uint16_t bRing = world.ActiveBlocks()[0];
  world.Blocks2D()[bRing].rot[0] = kInf;
  world.Blocks2D()[bRing].rot[1] = kNaN;
  BuildParticleRenderStaging(world, opts, staging);
  Check(AllStagedVerticesFiniteAndValid(staging), "Hollow ring with Inf/NaN rotation emits finite ring vertices");
  CheckEq(staging.vertexCount, std::size_t{128U}, "Two rings emit 128 finite vertices (fallback unrotated axes)");

  // 3. Adversarial viewport (NaN camRect / non-positive / +Inf zoom) culls cleanly without emitting NaN.
  opts.viewport.camRect = {kNaN, 0.0F, 1280.0F, 720.0F};
  BuildParticleRenderStaging(world, opts, staging);
  CheckEq(staging.vertexCount, std::size_t{0U}, "NaN camera viewport culls all world particles");

  opts.viewport.camRect = {0.0F, 0.0F, 1280.0F, 720.0F};
  opts.viewport.zoom = kInf;
  BuildParticleRenderStaging(world, opts, staging);
  CheckEq(staging.vertexCount, std::size_t{0U}, "+Inf camera zoom culls all world particles");

  opts.viewport.zoom = 1e38F;
  BuildParticleRenderStaging(world, opts, staging);
  Check(AllStagedVerticesFiniteAndValid(staging), "Extreme finite zoom overflowing screen coords skips cleanly");
}

void TestQuantizeYBandNonFiniteBandPxNoUb() {
  constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
  constexpr float kInf = std::numeric_limits<float>::infinity();

  ParticleWorld world(8U, 4U);
  EmitterLayerDef layer = EmitterLayerDef::MakeDefault();
  layer.size = {8.0F, 8.0F};
  const EffectId fx = world.Effects().UpsertEffect("ysort_fx", MakeSingleLayer(layer));
  BurstParams bp{};
  bp.x = 200.0F;
  bp.y = 200.0F;
  bp.explicitCount = 1U;
  static_cast<void>(world.Burst(fx, bp));

  ParticleRenderStaging staging{};
  staging.ResetCapacity(64U);

  const std::array<float, 6> badBands = {kNaN, kInf, -kInf, 0.0F, -4.0F, std::numeric_limits<float>::denorm_min()};
  for (const float bandPx : badBands) {
    ParticleRenderOptions opts{};
    opts.layerYSortUserData = &bandPx;
    opts.layerYSortFn = [](const void* ud, const std::uint32_t /*layer*/) noexcept -> ParticleLayerYSort {
      return ParticleLayerYSort{true, *static_cast<const float*>(ud)};
    };
    BuildParticleRenderStaging(world, opts, staging);
    Check(AllStagedVerticesFiniteAndValid(staging),
          "Adversarial Y-sort bandPx triggers no UBSan and emits valid quads");
    CheckEq(staging.batches.size(), std::size_t{1U}, "Valid particle still stages with sanitized depthBand");
  }
}

void TestFlipbookUvBoundsAndNonFiniteSanitization() {
  constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
  constexpr float kInf = std::numeric_limits<float>::infinity();

  ParticleWorld world(8U, 4U);
  EmitterLayerDef sprite = EmitterLayerDef::MakeDefault();
  sprite.renderMode = ParticleRenderMode::Sprite;
  sprite.size = {16.0F, 16.0F};
  sprite.textureSlot = 1U;
  sprite.uvFrameCount = 100U;  // Exceeds kMaxFlipbookFrames (64)
  sprite.flipbookFps = kInf;
  sprite.flipbookLoop = false;
  for (auto& uvFrame : sprite.uvFrames) {
    uvFrame = UvRect{kNaN, 0.0F, kInf, 1.0F};
  }
  const EffectId fx = world.Effects().UpsertEffect("bad_uv", MakeSingleLayer(sprite));
  BurstParams bp{};
  bp.x = 300.0F;
  bp.y = 300.0F;
  bp.explicitCount = 2U;
  static_cast<void>(world.Burst(fx, bp));

  ParticleRenderOptions opts{};
  opts.textureLookupFn = [](const void* /*ud*/, const std::uint32_t /*slot*/) noexcept -> SDL_Texture* {
    static std::uint64_t dummyTex = 1ULL;
    return reinterpret_cast<SDL_Texture*>(&dummyTex);
  };

  ParticleRenderStaging staging{};
  staging.ResetCapacity(64U);
  BuildParticleRenderStaging(world, opts, staging);
  Check(AllStagedVerticesFiniteAndValid(staging), "Non-finite flipbook UV rects fall back cleanly to unit UV");
  CheckEq(staging.vertexCount, std::size_t{8U}, "Textured particles emit 8 vertices with sanitized unit UV");
  Check(staging.vertices[0].tex_coord.x == 0.0F && staging.vertices[2].tex_coord.x == 1.0F,
        "Sanitized fallback UV matches unit quad [0,1]x[0,1]");
}

void TestSubmitStagedBatchesWrapAroundAndInvalidGuards() {
  ParticleRenderStaging staging{};
  staging.vertices.resize(8U);

  const int* validIdx = ParticleWorld::SharedQuadIndices().data();

  // 1. Unsigned wrap-around: SIZE_MAX - 2 + 4 wraps to 1 <= 8; must be rejected!
  StagedParticleBatch wrapBatch{};
  wrapBatch.firstVertex = std::numeric_limits<std::size_t>::max() - 2U;
  wrapBatch.vertexCount = 4U;
  wrapBatch.indexCount = 6U;
  wrapBatch.indices = validIdx;
  staging.batches.push_back(wrapBatch);

  // 2. Non-quad-aligned vertexCount = 3; must be rejected.
  StagedParticleBatch oddBatch{};
  oddBatch.firstVertex = 0U;
  oddBatch.vertexCount = 3U;
  oddBatch.indexCount = 6U;
  oddBatch.indices = validIdx;
  staging.batches.push_back(oddBatch);

  // 3. Null indices pointer; must be rejected.
  StagedParticleBatch nullIdxBatch{};
  nullIdxBatch.firstVertex = 0U;
  nullIdxBatch.vertexCount = 4U;
  nullIdxBatch.indexCount = 6U;
  nullIdxBatch.indices = nullptr;
  staging.batches.push_back(nullIdxBatch);

  // 4. Mismatched indexCount; must be rejected.
  StagedParticleBatch badIdxCountBatch{};
  badIdxCountBatch.firstVertex = 0U;
  badIdxCountBatch.vertexCount = 4U;
  badIdxCountBatch.indexCount = 12U;
  badIdxCountBatch.indices = validIdx;
  staging.batches.push_back(badIdxCountBatch);

  // 5. One valid batch (4 verts, 6 indices) at offset 4.
  StagedParticleBatch okBatch{};
  okBatch.firstVertex = 4U;
  okBatch.vertexCount = 4U;
  okBatch.indexCount = 6U;
  okBatch.indices = validIdx;
  staging.batches.push_back(okBatch);

  RenderQueue rq(16U);
  const std::uint32_t submitted = SubmitStagedParticleBatches(staging, rq);
  CheckEq(submitted, 1U, "SubmitStagedParticleBatches rejects wrap-around/malformed batches and returns exact count");
  CheckEq(rq.Size(), std::size_t{1U}, "RenderQueue receives only the 1 valid batch");
  CheckEq(rq.begin()->payload.particleBatch.vertices, staging.vertices.data() + 4U,
          "Valid batch points to exact staged vertex slice");
}

void TestPostBurstHotReloadDisableAndCapacityEdgeCases() {
  ParticleWorld world(8U, 4U);
  EmitterLayerDef ring = EmitterLayerDef::MakeDefault();
  ring.renderMode = ParticleRenderMode::Ring;
  ring.size = {24.0F, 24.0F};
  const EffectId fx = world.Effects().UpsertEffect("edge_ring", MakeSingleLayer(ring));
  BurstParams bp{};
  bp.x = 300.0F;
  bp.y = 300.0F;
  bp.explicitCount = 1U;
  static_cast<void>(world.Burst(fx, bp));

  ParticleRenderOptions opts{};
  ParticleRenderStaging staging{};

  // Sub-ring capacity (60 verts < 64 required for hollow ring) drops all 16 ring quads cleanly.
  staging.ResetCapacity(60U);
  BuildParticleRenderStaging(world, opts, staging);
  CheckEq(staging.vertexCount, std::size_t{0U}, "Sub-ring buffer emits 0 vertices");
  CheckEq(staging.droppedQuads, 16U, "Sub-ring buffer counts all 16 dropped ring segment quads");

  // Direct BuildParticleVertices with nullptr vertexBuf safely emits 0 verts and 0 batches.
  std::vector<ParticleWorld::RenderBlockRef> refs;
  const ParticleStagingStats nullStats = BuildParticleVertices(world, opts, nullptr, 0U, refs, nullptr, nullptr);
  CheckEq(nullStats.vertexCount, std::size_t{0U}, "BuildParticleVertices(nullptr) writes 0 vertices");
  CheckEq(nullStats.batchCount, 0U, "BuildParticleVertices(nullptr) reports 0 batches");

  // Hot-reload disabling the effect layer while live block exists skips block cleanly.
  world.Effects().GetEffectMutable(fx)->layers[0].enabled = false;
  staging.ResetCapacity(128U);
  BuildParticleRenderStaging(world, opts, staging);
  CheckEq(staging.vertexCount, std::size_t{0U}, "Disabled hot-reloaded effect emits 0 vertices");
  CheckEq(staging.batches.size(), std::size_t{0U}, "Disabled hot-reloaded effect emits 0 batches");
}

void TestHoistedViewportCheckAndFloatSqrtSpeedPath() {
  constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
  constexpr float kInf = std::numeric_limits<float>::infinity();

  ParticleWorld world(8U, 4U);
  ParticleRenderStaging staging{};
  staging.ResetCapacity(256U);

  // 1. Fixed UI block still renders when world camera camRect / zoom are non-finite.
  EmitterLayerDef fixedLayer = EmitterLayerDef::MakeDefault();
  fixedLayer.isFixed = true;
  fixedLayer.size = {12.0F, 12.0F};
  fixedLayer.renderMode = ParticleRenderMode::Stretched;
  fixedLayer.minStretch = 1.0F;
  fixedLayer.maxStretch = 6.0F;
  fixedLayer.stretchScale = 0.01F;
  fixedLayer.vertexColorMode = VertexColorMode::ShaderData;
  fixedLayer.materialId = 2U;
  fixedLayer.shaderSpeedRef = 500.0F;
  const EffectId fxFixed = world.Effects().UpsertEffect("fixed_speed", MakeSingleLayer(fixedLayer));

  BurstParams bp{};
  bp.x = 200.0F;
  bp.y = 200.0F;
  bp.explicitCount = 2U;
  static_cast<void>(world.Burst(fxFixed, bp));
  const std::uint16_t blkIdx = world.ActiveBlocks()[0];
  // Particle 0: exact 3-4-5 triangle (speed = 500.0 -> speedNorm = 1.0, float sqrt fast path).
  world.Blocks2D()[blkIdx].vx[0] = 300.0F;
  world.Blocks2D()[blkIdx].vy[0] = 400.0F;
  // Particle 1: near-FLT_MAX velocity whose float sum of squares overflows (double fallback path).
  world.Blocks2D()[blkIdx].vx[1] = 3.4e38F;
  world.Blocks2D()[blkIdx].vy[1] = 3.4e38F;

  ParticleRenderOptions opts{};
  opts.rendererIsGpu = true;
  opts.viewport.camRect = {kNaN, kInf, kNaN, kNaN};
  opts.viewport.zoom = kInf;
  opts.viewport.winW = 1280.0F;
  opts.viewport.winH = 720.0F;
  BuildParticleRenderStaging(world, opts, staging);
  Check(AllStagedVerticesFiniteAndValid(staging),
        "Fixed particles survive NaN world camera and overflow velocities cleanly");
  CheckEq(staging.vertexCount, std::size_t{8U}, "Both fixed particles render despite non-finite world camera");
  Check(std::abs(staging.vertices[0].color.b - 1.0F) < 1e-4F,
        "Float sqrt fast path computes exact 3-4-5 speedNorm == 1.0");
  Check(std::abs(staging.vertices[4].color.b - 1.0F) < 1e-4F,
        "Overflow fallback clamps extreme finite velocity speedNorm to 1.0");

  // 2. Non-finite winW culls fixed block at block level cleanly.
  opts.viewport.winW = kNaN;
  BuildParticleRenderStaging(world, opts, staging);
  CheckEq(staging.vertexCount, std::size_t{0U}, "Non-finite winW culls fixed particle block cleanly");
}

}  // namespace

OCTARINE_TEST_SUITE(ParticleRenderFuzzRegressionTest) {
  TestStagingVsWrapperByteParity();
  TestAdversarialNonFiniteColorAndAlpha();
  TestAdversarialNonFinitePositionsStretchedAndRing();
  TestQuantizeYBandNonFiniteBandPxNoUb();
  TestFlipbookUvBoundsAndNonFiniteSanitization();
  TestSubmitStagedBatchesWrapAroundAndInvalidGuards();
  TestPostBurstHotReloadDisableAndCapacityEdgeCases();
  TestHoistedViewportCheckAndFloatSqrtSpeedPath();
  return octarine::test::ReportSummary("ParticleRenderFuzzRegressionTest");
}
