#include <SDL3/SDL.h>
#include <fuzzer/FuzzedDataProvider.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "Components/CameraComponents.h"
#include "ECS/Registry.h"
#include "Game/GameConfig.h"
#include "Renderer/RenderQueue.h"
#include "Systems/Particles/ParticleEffectDef.h"
#include "Systems/Particles/ParticleTypes.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/Particles/ParticleWorldRender.h"
#include "Systems/Particles/ParticleWorldSim.h"

namespace {

using octarine::BlendMode;
using octarine::particles::BuildParticleRenderStaging;
using octarine::particles::BuildParticleVertices;
using octarine::particles::BurstParams;
using octarine::particles::CurveInterp;
using octarine::particles::EffectId;
using octarine::particles::EmitterLayerDef;
using octarine::particles::ParticleBlock2D;
using octarine::particles::ParticleBlockHeight;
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
using octarine::particles::StepWithClocks;
using octarine::particles::SubmitStagedParticleBatches;
using octarine::particles::UvRect;
using octarine::particles::VertexColorMode;

inline void FuzzCheck(const bool cond, const char* msg) {
  if (!cond) {
    std::fprintf(stderr, "FUZZ INVARIANT VIOLATION: %s\n", msg);
    std::abort();
  }
}

float ConsumeAdversarialFloat(FuzzedDataProvider& fdp) {
  static constexpr std::array<float, 18> kSpecials = {
      0.0F,
      -0.0F,
      1.0F,
      -1.0F,
      0.5F,
      std::numeric_limits<float>::min(),
      std::numeric_limits<float>::denorm_min(),
      std::numeric_limits<float>::max(),
      std::numeric_limits<float>::lowest(),
      std::numeric_limits<float>::infinity(),
      -std::numeric_limits<float>::infinity(),
      std::numeric_limits<float>::quiet_NaN(),
      -std::numeric_limits<float>::quiet_NaN(),
      1e20F,
      -1e20F,
      1e38F,
      1e-7F,
      1e-12F,
  };
  const std::uint8_t kind = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 7);
  if (kind < 4U) {
    return fdp.ConsumeFloatingPointInRange<float>(-600.0F, 1400.0F);
  }
  if (kind < 6U) {
    return std::bit_cast<float>(fdp.ConsumeIntegral<std::uint32_t>());
  }
  return kSpecials[fdp.ConsumeIntegralInRange<std::size_t>(0, kSpecials.size() - 1U)];
}

float ConsumeFloat(FuzzedDataProvider& fdp, const bool adversarial, const float lo, const float hi) {
  if (adversarial && fdp.ConsumeBool()) {
    return ConsumeAdversarialFloat(fdp);
  }
  return fdp.ConsumeFloatingPointInRange<float>(lo, hi);
}

BlendMode ConsumeBlendMode(FuzzedDataProvider& fdp) {
  static constexpr std::array<BlendMode, 6> kModes = {
      BlendMode::None, BlendMode::Blend, BlendMode::Add, BlendMode::Mod, BlendMode::Mul, BlendMode::BlendPremultiplied,
  };
  return kModes[fdp.ConsumeIntegralInRange<std::size_t>(0, kModes.size() - 1U)];
}

ParticleRenderMode ConsumeRenderMode(FuzzedDataProvider& fdp) {
  static constexpr std::array<ParticleRenderMode, 4> kModes = {
      ParticleRenderMode::Quad,
      ParticleRenderMode::Sprite,
      ParticleRenderMode::Stretched,
      ParticleRenderMode::Ring,
  };
  return kModes[fdp.ConsumeIntegralInRange<std::size_t>(0, kModes.size() - 1U)];
}

struct FuzzYSortTable {
  std::array<ParticleLayerYSort, 8> entries{};
};

ParticleLayerYSort FuzzYSortLookup(const void* userData, const std::uint32_t layer) noexcept {
  const auto* tbl = static_cast<const FuzzYSortTable*>(userData);
  return tbl->entries[layer & 7U];
}

// Synthetic opaque SDL_Texture* sentinel addresses (never dereferenced by ParticleWorldRender).
struct SyntheticTextureBank {
  std::array<std::uint64_t, 5> sentinels{0ULL, 1ULL, 2ULL, 3ULL, 4ULL};
};

SDL_Texture* FuzzTextureLookup(const void* userData, const std::uint32_t slot) noexcept {
  const auto* bank = static_cast<const SyntheticTextureBank*>(userData);
  if (slot == 0U) {
    return nullptr;
  }
  const std::size_t idx = (slot % (bank->sentinels.size() - 1U)) + 1U;
  return reinterpret_cast<SDL_Texture*>(const_cast<std::uint64_t*>(&bank->sentinels[idx]));
}

bool VisibilityRejectAll(void* /*ud*/, float /*wx*/, float /*wy*/, int /*layer*/) noexcept { return false; }

bool VisibilityCheckerboard(void* ud, const float wx, const float wy, const int layer) noexcept {
  const float threshold = *static_cast<const float*>(ud);
  return (wx + wy + static_cast<float>(layer)) >= threshold;
}

void PopulateEmitterLayer(FuzzedDataProvider& fdp, const bool adversarial, EmitterLayerDef& l) {
  l = EmitterLayerDef::MakeDefault();
  l.renderMode = ConsumeRenderMode(fdp);
  l.blendMode = ConsumeBlendMode(fdp);
  l.vertexColorMode = fdp.ConsumeBool() ? VertexColorMode::ShaderData : VertexColorMode::Rgba;
  l.lifetime = {0.5F, 2.0F};
  l.size = {ConsumeFloat(fdp, adversarial, 0.0F, 64.0F), ConsumeFloat(fdp, adversarial, 0.0F, 64.0F)};
  l.aspectRatio = ConsumeFloat(fdp, adversarial, -2.0F, 4.0F);
  l.minStretch = ConsumeFloat(fdp, adversarial, -1.0F, 4.0F);
  l.maxStretch = ConsumeFloat(fdp, adversarial, -1.0F, 16.0F);
  l.stretchScale = ConsumeFloat(fdp, adversarial, -0.5F, 2.0F);
  l.shaderSpeedRef = ConsumeFloat(fdp, adversarial, -10.0F, 500.0F);
  l.zScale = ConsumeFloat(fdp, adversarial, -2.0F, 4.0F);
  l.shadowAlpha = ConsumeFloat(fdp, adversarial, -0.5F, 1.5F);
  l.shadowScale = ConsumeFloat(fdp, adversarial, -1.0F, 3.0F);
  l.hasHeight = fdp.ConsumeBool();
  l.drawShadow = fdp.ConsumeBool();
  l.layer = fdp.ConsumeIntegralInRange<std::int32_t>(-2, 10);
  l.shadowLayer = fdp.ConsumeIntegralInRange<std::int32_t>(-2, 10);
  l.materialId = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 4);
  l.textureSlot = fdp.ConsumeIntegralInRange<std::uint32_t>(0, 4);
  l.snapToPixel = fdp.ConsumeBool();
  l.isFixed = fdp.ConsumeBool();
  l.enabled = true;
  l.mutedByAuthoring = false;

  l.reducedFlash.disableLayer = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 5) == 0U;
  l.reducedFlash.hasBlendOverride = fdp.ConsumeBool();
  l.reducedFlash.blendOverride = ConsumeBlendMode(fdp);
  l.reducedFlash.alphaScale = ConsumeFloat(fdp, adversarial, -0.5F, 2.0F);
  l.reducedFlash.sizeScale = ConsumeFloat(fdp, adversarial, -0.5F, 2.0F);

  static constexpr std::array<std::uint16_t, 8> kUvCounts = {0U, 1U, 2U, 4U, 8U, 16U, 64U, 70U};
  l.uvFrameCount = kUvCounts[fdp.ConsumeIntegralInRange<std::size_t>(0, kUvCounts.size() - 1U)];
  l.flipbookFps = ConsumeFloat(fdp, adversarial, -10.0F, 60.0F);
  l.flipbookLoop = fdp.ConsumeBool();
  const std::uint16_t fillFrames =
      std::min<std::uint16_t>(l.uvFrameCount, static_cast<std::uint16_t>(octarine::particles::kMaxFlipbookFrames));
  for (std::uint16_t f = 0U; f < fillFrames; ++f) {
    const float u0 = static_cast<float>(f) / static_cast<float>(std::max<std::uint16_t>(1U, fillFrames));
    const float u1 = static_cast<float>(f + 1U) / static_cast<float>(std::max<std::uint16_t>(1U, fillFrames));
    l.uvFrames[f] = UvRect{u0, 0.0F, u1, 1.0F};
  }
  if (adversarial && fillFrames > 0U && fdp.ConsumeBool()) {
    const std::uint16_t badIdx = fdp.ConsumeIntegralInRange<std::uint16_t>(0U, fillFrames - 1U);
    l.uvFrames[badIdx] = UvRect{ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp),
                                ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp)};
  }

  l.sizeLut.FillConstant(ConsumeFloat(fdp, adversarial, 0.0F, 3.0F));
  l.sizeLut.interp = fdp.ConsumeBool() ? CurveInterp::Step : CurveInterp::Linear;
  l.colorLut.FillConstant(SDL_FColor{
      ConsumeFloat(fdp, adversarial, 0.0F, 1.0F),
      ConsumeFloat(fdp, adversarial, 0.0F, 1.0F),
      ConsumeFloat(fdp, adversarial, 0.0F, 1.0F),
      ConsumeFloat(fdp, adversarial, 0.0F, 1.0F),
  });
  l.colorLut.interp = fdp.ConsumeBool() ? CurveInterp::Step : CurveInterp::Linear;
}

void PerturbActiveBlocksAdversarially(FuzzedDataProvider& fdp, ParticleWorld& world) {
  for (const std::uint16_t bIdx : world.ActiveBlocks()) {
    ParticleWorld::BlockHeader& hdr = world.Headers()[bIdx];
    ParticleBlock2D& blk = world.Blocks2D()[bIdx];
    ParticleBlockHeight* hBlk =
        (hdr.heightBlockIdx != ParticleWorld::kInvalidBlock) ? &world.BlocksHeight()[hdr.heightBlockIdx] : nullptr;

    if (fdp.ConsumeBool()) {
      hdr.scale = ConsumeAdversarialFloat(fdp);
    }
    if (fdp.ConsumeBool()) {
      hdr.sortAnchorY = ConsumeAdversarialFloat(fdp);
    }
    if (fdp.ConsumeBool()) {
      hdr.tint = SDL_FColor{ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp),
                            ConsumeAdversarialFloat(fdp)};
    }

    const std::uint16_t perturbCount = std::min<std::uint16_t>(hdr.count, 8U);
    for (std::uint16_t i = 0U; i < perturbCount && fdp.remaining_bytes() > 0; ++i) {
      const std::uint16_t slot = fdp.ConsumeIntegralInRange<std::uint16_t>(0U, hdr.count - 1U);
      const std::uint8_t fieldMask = fdp.ConsumeIntegral<std::uint8_t>();
      if (fieldMask & 0x01U) blk.x[slot] = ConsumeAdversarialFloat(fdp);
      if (fieldMask & 0x02U) blk.y[slot] = ConsumeAdversarialFloat(fdp);
      if (fieldMask & 0x04U) blk.vx[slot] = ConsumeAdversarialFloat(fdp);
      if (fieldMask & 0x08U) blk.vy[slot] = ConsumeAdversarialFloat(fdp);
      if (fieldMask & 0x10U) blk.t[slot] = ConsumeAdversarialFloat(fdp);
      if (fieldMask & 0x20U) blk.invLife[slot] = ConsumeAdversarialFloat(fdp);
      if (fieldMask & 0x40U) blk.rot[slot] = ConsumeAdversarialFloat(fdp);
      if ((fieldMask & 0x80U) && hBlk != nullptr) hBlk->z[slot] = ConsumeAdversarialFloat(fdp);
      blk.packedMeta[slot] = fdp.ConsumeIntegral<std::uint32_t>();
    }
  }
}

void ApplyPostBurstMutations(FuzzedDataProvider& fdp, ParticleWorld& world, const std::array<EffectId, 3>& effectIds,
                             const std::uint8_t effectCount) {
  const std::uint8_t mut = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 6);
  if (mut == 0U) {
    return;
  }
  const EffectId id = effectIds[fdp.ConsumeIntegralInRange<std::uint8_t>(0, effectCount - 1U)];
  if (mut == 1U) {
    // Hot-reload disable or mute layer while live blocks still exist.
    if (auto* def = world.Effects().GetEffectMutable(id)) {
      if (def->layerCount > 0U) {
        if (fdp.ConsumeBool()) {
          def->layers[0].enabled = false;
        } else {
          def->layers[0].mutedByAuthoring = true;
        }
      }
    }
  } else if (mut == 2U) {
    // Shrink layerCount so existing block's hdr.layerIdx >= effect->layerCount.
    if (auto* def = world.Effects().GetEffectMutable(id)) {
      def->layerCount = 0U;
    }
  } else if (mut == 3U) {
    // Invalidate scene-scoped effects while blocks remain active.
    if (auto* def = world.Effects().GetEffectMutable(id)) {
      def->sceneScoped = true;
    }
    world.Effects().ClearSceneScoped();
  } else if (mut == 4U) {
    // Toggle ReducedFlash ON after particles spawned so reducedFlash.disableLayer filters live blocks.
    world.SetReducedFlash(true);
    if (auto* def = world.Effects().GetEffectMutable(id)) {
      for (std::uint32_t li = 0U; li < def->layerCount; ++li) {
        def->layers[li].reducedFlash.disableLayer = true;
      }
    }
  } else if (mut == 5U) {
    // Zero out an active block's count to test empty-block header skipping.
    if (!world.ActiveBlocks().empty()) {
      const std::uint16_t bIdx = world.ActiveBlocks()[0];
      world.Headers()[bIdx].count = 0U;
    }
  } else if (mut == 6U) {
    // Disable ALL effects to hit blockRefsScratch.empty() early return.
    for (std::uint8_t e = 0U; e < effectCount; ++e) {
      if (auto* def = world.Effects().GetEffectMutable(effectIds[e])) {
        for (std::uint32_t li = 0U; li < def->layerCount; ++li) {
          def->layers[li].enabled = false;
        }
      }
    }
  }
}

void ValidateStagedOutput(const ParticleRenderStaging& staging) {
  FuzzCheck(staging.vertexCount <= staging.vertices.size(), "staging.vertexCount exceeds buffer capacity");
  FuzzCheck((staging.vertexCount % 4U) == 0U, "staging.vertexCount must be quad-aligned (multiple of 4)");

  const auto& sharedIndices = ParticleWorld::SharedQuadIndices();
  std::size_t sumBatchVerts = 0U;
  for (const StagedParticleBatch& b : staging.batches) {
    FuzzCheck(b.vertexCount > 0U, "Staged batch has zero vertexCount");
    FuzzCheck((b.vertexCount % 4U) == 0U, "Staged batch vertexCount is not a multiple of 4");
    FuzzCheck(b.firstVertex <= staging.vertexCount, "Staged batch firstVertex out of range");
    FuzzCheck(b.vertexCount <= staging.vertexCount - b.firstVertex, "Staged batch overflows staged vertexCount");
    FuzzCheck(b.indexCount == (b.vertexCount / 4U) * 6U, "Staged batch indexCount != (vertexCount / 4) * 6");
    FuzzCheck(b.indices == sharedIndices.data(), "Staged batch indices must reference SharedQuadIndices");
    sumBatchVerts += b.vertexCount;

    // Verify chunked index validity matching Renderer::DrawParticleBatch slicing.
    const std::size_t maxChunkVerts = static_cast<std::size_t>(kMaxParticleBatchVerts);
    for (std::size_t offset = 0U; offset < b.vertexCount; offset += maxChunkVerts) {
      const std::size_t sliceVerts = std::min(maxChunkVerts, b.vertexCount - offset);
      const std::size_t sliceIndices = (sliceVerts / 4U) * 6U;
      FuzzCheck(sliceIndices <= sharedIndices.size(), "Slice indexCount exceeds SharedQuadIndices capacity");
      const int lastIdx = b.indices[sliceIndices - 1U];
      FuzzCheck(b.indices[0] >= 0 && lastIdx >= 0 && static_cast<std::size_t>(lastIdx) < sliceVerts,
                "Index out of bounds for vertex slice");
    }
  }
  FuzzCheck(sumBatchVerts == staging.vertexCount, "Sum of batch vertexCounts must equal staging.vertexCount");

  for (std::size_t i = 0U; i < staging.vertexCount; ++i) {
    const SDL_Vertex& v = staging.vertices[i];
    FuzzCheck(std::isfinite(v.position.x) && std::isfinite(v.position.y), "Emitted vertex has non-finite position");
    FuzzCheck(
        std::isfinite(v.color.r) && std::isfinite(v.color.g) && std::isfinite(v.color.b) && std::isfinite(v.color.a),
        "Emitted vertex has non-finite color");
    FuzzCheck(v.color.r >= 0.0F && v.color.r <= 1.0F && v.color.g >= 0.0F && v.color.g <= 1.0F && v.color.b >= 0.0F &&
                  v.color.b <= 1.0F && v.color.a >= 0.0F && v.color.a <= 1.0F,
              "Emitted vertex color out of [0, 1] range");
    FuzzCheck(std::isfinite(v.tex_coord.x) && std::isfinite(v.tex_coord.y), "Emitted vertex has non-finite tex_coord");
  }
}

void FuzzSubmitAdversarialStaging(FuzzedDataProvider& fdp) {
  ParticleRenderStaging badStaging{};
  const std::size_t vSize = fdp.ConsumeIntegralInRange<std::size_t>(0U, 32U);
  badStaging.vertices.resize(vSize);

  const std::uint8_t batchCount = fdp.ConsumeIntegralInRange<std::uint8_t>(1, 4);
  for (std::uint8_t i = 0U; i < batchCount; ++i) {
    StagedParticleBatch b{};
    const std::uint8_t offsetKind = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 4);
    if (offsetKind == 0U) {
      b.firstVertex = std::numeric_limits<std::size_t>::max() - fdp.ConsumeIntegralInRange<std::size_t>(0U, 16U);
    } else if (offsetKind == 1U) {
      b.firstVertex = fdp.ConsumeIntegralInRange<std::size_t>(0U, 64U);
    } else {
      b.firstVertex = 0U;
    }
    const std::uint8_t countKind = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 4);
    if (countKind == 0U) {
      b.vertexCount = 0U;
    } else if (countKind == 1U) {
      b.vertexCount = 3U;  // non-multiple of 4
    } else if (countKind == 2U) {
      b.vertexCount = static_cast<std::size_t>(std::numeric_limits<int>::max()) + 4U;
    } else {
      b.vertexCount = fdp.ConsumeIntegralInRange<std::size_t>(1U, 16U) * 4U;
    }
    b.indexCount = (b.vertexCount / 4U) * 6U;
    b.indices = fdp.ConsumeBool() ? ParticleWorld::SharedQuadIndices().data() : nullptr;
    b.renderLayer = fdp.ConsumeIntegralInRange<std::int32_t>(-4, 16);
    b.blendMode = ConsumeBlendMode(fdp);
    badStaging.batches.push_back(b);
  }

  RenderQueue rq(32U);
  const std::uint32_t submitted = SubmitStagedParticleBatches(badStaging, rq);
  FuzzCheck(submitted == static_cast<std::uint32_t>(rq.Size()), "Submitted count must equal RenderQueue size");
  for (const auto& key : rq) {
    const auto& pb = key.payload.particleBatch;
    FuzzCheck(pb.vertexCount > 0 && (pb.vertexCount % 4) == 0, "Submitted batch has invalid vertexCount");
    FuzzCheck(pb.vertices >= badStaging.vertices.data() &&
                  pb.vertices + pb.vertexCount <= badStaging.vertices.data() + badStaging.vertices.size(),
              "Submitted batch vertex range is out of bounds of staging buffer");
  }
}

void VerifyWrapperParity(FuzzedDataProvider& fdp, ParticleWorld& world, const ParticleRenderViewport& vp,
                         const bool rendererIsGpu, const ParticleRenderStaging& staging) {
  Registry reg;
  const bool omitCamera = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 7) == 0U;
  const bool omitConfig = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 7) == 0U;
  const bool tinyZoom = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 7) == 0U;

  if (!omitConfig) {
    GameConfig cfg;
    cfg.windowWidth = static_cast<int>(std::clamp(vp.winW, 1.0F, 8192.0F));
    cfg.windowHeight = static_cast<int>(std::clamp(vp.winH, 1.0F, 8192.0F));
    reg.Set<GameConfig>(cfg);
  }
  if (!omitCamera) {
    CameraComponent cam{};
    cam.viewport = vp.camRect;
    cam.zoom = tinyZoom ? 0.0F : vp.zoom;
    reg.Set<CameraComponent>(cam);
  }

  RenderQueue rqFromWrapper(128U);
  world.ResetTelemetryCounters();
  world.SetVertexScratchMaxQuadsForTest(static_cast<std::uint32_t>(staging.vertices.size() / 4U));
  RenderParticleWorld(world, reg, rqFromWrapper, rendererIsGpu);

  if (omitCamera || omitConfig || tinyZoom) {
    // Only exercise the fallback ResolveRenderViewport branches without comparing against custom vp.
    return;
  }

  RenderQueue rqFromStaging(128U);
  const std::uint32_t submitted = SubmitStagedParticleBatches(staging, rqFromStaging);
  FuzzCheck(submitted == static_cast<std::uint32_t>(staging.batches.size()), "Submitted batch count mismatch");

  FuzzCheck(rqFromStaging.Size() == rqFromWrapper.Size(), "Wrapper vs staging batch count mismatch");
  auto itA = rqFromStaging.begin();
  auto itB = rqFromWrapper.begin();
  for (; itA != rqFromStaging.end(); ++itA, ++itB) {
    FuzzCheck(itA->sortKey == itB->sortKey, "Wrapper vs staging RenderKey sortKey mismatch");
    const auto& pa = itA->payload.particleBatch;
    const auto& pb = itB->payload.particleBatch;
    FuzzCheck(pa.vertexCount == pb.vertexCount && pa.indexCount == pb.indexCount && pa.blendMode == pb.blendMode &&
                  pa.texture == pb.texture,
              "Wrapper vs staging ParticleBatchCommand metadata mismatch");
    if (pa.vertexCount > 0) {
      FuzzCheck(
          std::memcmp(pa.vertices, pb.vertices, static_cast<std::size_t>(pa.vertexCount) * sizeof(SDL_Vertex)) == 0,
          "Wrapper vs staging SDL_Vertex bytes diverge");
    }
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, const std::size_t size) {
  if (size < 4U) {
    return 0;
  }
  FuzzedDataProvider fdp(data, size);

  const std::uint8_t mode = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 5);
  if (mode == 5U) {
    FuzzSubmitAdversarialStaging(fdp);
    return 0;
  }

  static ParticleWorld world(16U, 8U);
  static ParticleRenderStaging staging{};
  static SyntheticTextureBank texBank{};

  world.ClearActive();
  world.ResetTelemetryCounters();
  world.SetVisibilityPredicate(nullptr, nullptr);
  world.SetSeed(fdp.ConsumeIntegral<std::uint32_t>());
  world.SetReducedFlash(fdp.ConsumeBool());
  world.SetQualityTier(3U);
  world.SetBudgetScale(1.0F);

  const bool adversarial = (mode == 1U || mode == 2U);
  const bool checkParity = (mode == 3U);
  const bool postMutate = (mode == 4U);

  static constexpr std::array<const char*, 3> kEffectNames = {"fuzz_fx0", "fuzz_fx1", "fuzz_fx2"};
  const std::uint8_t effectCount = fdp.ConsumeIntegralInRange<std::uint8_t>(1, 3);
  std::array<EffectId, 3> effectIds{};
  for (std::uint8_t e = 0U; e < effectCount; ++e) {
    ParticleEffectDef def = ParticleEffectDef::MakeDefault();
    def.layerCount = fdp.ConsumeIntegralInRange<std::uint32_t>(1U, 3U);
    for (std::uint32_t li = 0U; li < def.layerCount; ++li) {
      PopulateEmitterLayer(fdp, adversarial, def.layers[li]);
      if (checkParity) {
        def.layers[li].textureSlot = 0U;
      }
    }
    effectIds[e] = world.Effects().UpsertEffect(kEffectNames[e], def);
  }

  const std::uint8_t burstOps = fdp.ConsumeIntegralInRange<std::uint8_t>(1, 4);
  for (std::uint8_t b = 0U; b < burstOps && fdp.remaining_bytes() > 0; ++b) {
    BurstParams bp{};
    bp.x = ConsumeFloat(fdp, adversarial, -200.0F, 1480.0F);
    bp.y = ConsumeFloat(fdp, adversarial, -200.0F, 920.0F);
    bp.scale = ConsumeFloat(fdp, adversarial, 0.0F, 4.0F);
    bp.explicitCount = fdp.ConsumeIntegralInRange<std::uint32_t>(1U, 64U);
    bp.clipId = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 3);
    bp.fixedOverride = fdp.ConsumeIntegralInRange<std::int8_t>(-1, 1);
    bp.layerOverride = fdp.ConsumeIntegralInRange<std::int32_t>(-1, 8);
    bp.tint = SDL_FColor{
        ConsumeFloat(fdp, adversarial, 0.0F, 1.0F),
        ConsumeFloat(fdp, adversarial, 0.0F, 1.0F),
        ConsumeFloat(fdp, adversarial, 0.0F, 1.0F),
        ConsumeFloat(fdp, adversarial, 0.0F, 1.0F),
    };
    const std::uint8_t fxIdx = fdp.ConsumeIntegralInRange<std::uint8_t>(0, effectCount - 1U);
    static_cast<void>(world.Burst(effectIds[fxIdx], bp));
  }

  if (fdp.ConsumeBool()) {
    const float dt = fdp.ConsumeFloatingPointInRange<float>(0.0F, 0.5F);
    StepWithClocks(world, dt, dt, nullptr);
  }

  if (adversarial) {
    PerturbActiveBlocksAdversarially(fdp, world);
  }
  if (postMutate) {
    ApplyPostBurstMutations(fdp, world, effectIds, effectCount);
  }

  float visThreshold = 200.0F;
  const std::uint8_t visMode = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 3);
  if (visMode == 1U) {
    world.SetVisibilityPredicate(&VisibilityRejectAll, nullptr);
  } else if (visMode == 2U) {
    visThreshold = ConsumeFloat(fdp, adversarial, -500.0F, 1500.0F);
    world.SetVisibilityPredicate(&VisibilityCheckerboard, &visThreshold);
  }

  ParticleRenderOptions options{};
  options.rendererIsGpu = fdp.ConsumeBool();
  options.viewport.camRect = {
      ConsumeFloat(fdp, adversarial, -500.0F, 500.0F),
      ConsumeFloat(fdp, adversarial, -500.0F, 500.0F),
      ConsumeFloat(fdp, adversarial, 1.0F, 2000.0F),
      ConsumeFloat(fdp, adversarial, 1.0F, 2000.0F),
  };
  options.viewport.zoom = ConsumeFloat(fdp, adversarial, 0.01F, 4.0F);
  options.viewport.winW = ConsumeFloat(fdp, adversarial, 1.0F, 2000.0F);
  options.viewport.winH = ConsumeFloat(fdp, adversarial, 1.0F, 2000.0F);
  if (checkParity) {
    options.viewport.zoom = (options.viewport.zoom > 0.001F) ? options.viewport.zoom : 1.0F;
    options.viewport.winW = std::floor(std::clamp(options.viewport.winW, 1.0F, 8192.0F));
    options.viewport.winH = std::floor(std::clamp(options.viewport.winH, 1.0F, 8192.0F));
  }

  FuzzYSortTable ySortTbl{};
  for (auto& e : ySortTbl.entries) {
    e.enabled = fdp.ConsumeBool();
    e.bandPx = ConsumeFloat(fdp, adversarial, -10.0F, 128.0F);
  }
  if (!checkParity && fdp.ConsumeBool()) {
    options.layerYSortFn = &FuzzYSortLookup;
    options.layerYSortUserData = &ySortTbl;
  }
  if (!checkParity && fdp.ConsumeBool()) {
    options.textureLookupFn = &FuzzTextureLookup;
    options.textureLookupUserData = &texBank;
  }

  // Test edge vertex capacities including 0, non-multiple-of-4, smaller than 64-vert ring, and roomy.
  static constexpr std::array<std::size_t, 8> kCaps = {0U, 3U, 4U, 16U, 60U, 64U, 256U, 2048U};
  const std::size_t cap = kCaps[fdp.ConsumeIntegralInRange<std::size_t>(0, kCaps.size() - 1U)];
  if (!checkParity && fdp.ConsumeIntegralInRange<std::uint8_t>(0, 15) == 0U) {
    // Exercise BuildParticleVertices directly with emitBatch == nullptr (both null and non-null buffer).
    std::vector<ParticleWorld::RenderBlockRef> refs;
    if (cap == 0U) {
      const ParticleStagingStats st = BuildParticleVertices(world, options, nullptr, 0U, refs, nullptr, nullptr);
      FuzzCheck(st.vertexCount == 0U && st.batchCount == 0U, "nullptr vertexBuf must emit 0 verts and 0 batches");
    } else {
      staging.ResetCapacity(cap);
      const ParticleStagingStats st =
          BuildParticleVertices(world, options, staging.vertices.data(), cap, refs, nullptr, nullptr);
      FuzzCheck(st.vertexCount <= cap && (st.vertexCount % 4U) == 0U, "Direct BuildParticleVertices invariants");
    }
    return 0;
  }

  if (checkParity) {
    const std::size_t quadAlignedCap = std::max<std::size_t>(4U, (cap / 4U) * 4U);
    staging.ResetCapacity(quadAlignedCap);
  } else {
    staging.ResetCapacity(cap);
  }

  BuildParticleRenderStaging(world, options, staging);
  ValidateStagedOutput(staging);

  if (checkParity) {
    VerifyWrapperParity(fdp, world, options.viewport, options.rendererIsGpu, staging);
  }

  return 0;
}
