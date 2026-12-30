#include "Systems/Particles/ParticleWorldSim.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "ECS/Context.h"
#include "ECS/Registry.h"
#include "Game/EngineOptions.h"
#include "Game/GameConfig.h"
#include "General/ThreadPool.h"

namespace octarine::particles {

namespace {

// FrameLoop already clamps raw frameDt to options.maxFrameDt; allow timeScale (up to 8x)
// and fast-forward multi-substeps (simSubSteps * stepDt) to pass through without truncation.
constexpr float kMaxStepDt = 2.0F;
constexpr float kMinDistSq = 1e-4F;
constexpr float kKillAgeMarker = 2.0F;
constexpr std::size_t kParallelBlockThreshold = 48U;

struct AttractorSnapshot {
  float x = 0.0F;
  float y = 0.0F;
  float strength = 0.0F;
  float radius = 0.0F;
  float invRadius = 0.0F;
  float tangentStrength = 0.0F;
  float killRadiusSq = 0.0F;
  std::uint32_t channelMask = 0U;
};

[[nodiscard]] float SanitizeDt(const float dt) noexcept {
  if (!std::isfinite(dt) || dt <= 0.0F) {
    return 0.0F;
  }
  return std::min(dt, kMaxStepDt);
}

[[nodiscard]] float SelectClockDt(const ParticleWorld& world, const EmitterClock clock, const bool isStudioPreview,
                                  const float simDt, const float unscaledDt) noexcept {
  if (isStudioPreview && world.HasStudioPreviewClockOverride()) {
    return SanitizeDt(world.StudioPreviewClockDt());
  }
  return (clock == EmitterClock::Unscaled) ? unscaledDt : simDt;
}

[[nodiscard]] std::uint32_t CollectActiveAttractors(
    const ParticleWorld& world, std::array<AttractorSnapshot, ParticleWorld::kMaxAttractors>& out) noexcept {
  std::uint32_t count = 0U;
  for (const auto& slot : world.Attractors()) {
    if (!slot.inUse || !slot.enabled) {
      continue;
    }
    out[count++] = AttractorSnapshot{
        slot.x,           slot.y, slot.strength, slot.radius, slot.invRadius, slot.tangentStrength, slot.killRadiusSq,
        slot.channelMask,
    };
  }
  return count;
}

[[nodiscard]] bool AdvanceSingleEmitterLayer(ParticleWorld& world, const std::uint16_t slotIdx,
                                             ParticleWorld::EmitterSlot& em, const ParticleEffectDef& effect,
                                             const std::uint32_t l, const float dt, const bool reducedFlash,
                                             const float budget) noexcept {
  const EmitterLayerDef& layer = effect.layers[l];
  if (!layer.IsActive() || layer.emissionRate <= 0.0F) {
    return false;
  }
  if (em.elapsed < layer.startDelay) {
    return true;
  }
  const float effectiveDuration = (em.duration >= 0.0F) ? em.duration : layer.duration;
  if (effectiveDuration > 0.0F && !layer.looping && (em.elapsed - layer.startDelay) >= effectiveDuration) {
    return false;
  }

  const float rfScale = reducedFlash ? layer.reducedFlash.countScale : 1.0F;
  const float rate = layer.emissionRate * em.rateScale * em.intensity * budget * rfScale;
  if (!std::isfinite(rate) || rate <= 0.0F) {
    return true;
  }

  const double nextAcc = static_cast<double>(em.emitAccumulators[l]) + (static_cast<double>(rate) * dt);
  if (!std::isfinite(nextAcc) || nextAcc <= 0.0) {
    em.emitAccumulators[l] = 0.0F;
    return true;
  }
  constexpr auto kMaxEmitPerStep = static_cast<double>(ParticleWorld::kMaxBlockCount * ParticleWorld::kBlockSize);
  const auto toEmit = static_cast<std::uint32_t>(std::floor(std::min(nextAcc, kMaxEmitPerStep)));
  em.emitAccumulators[l] = static_cast<float>(std::max(0.0, nextAcc - static_cast<double>(toEmit)));
  if (toEmit > 0U) {
    static_cast<void>(world.EmitLayerParticles(
        em.effectId, effect, static_cast<std::uint16_t>(l), slotIdx, em.x + em.offsetX, em.y + em.offsetY, em.rotation,
        em.scale, em.radiusOverride, em.tint, em.layerOverride, em.clipId, em.fixedOverride, em.studioPreview, toEmit));
  }
  return true;
}

void AdvanceEmitterContinuousLayers(ParticleWorld& world, const std::uint16_t slotIdx, ParticleWorld::EmitterSlot& em,
                                    const ParticleEffectDef& effect, const float dt) noexcept {
  em.elapsed += dt;
  const bool reducedFlash = world.ReducedFlash();
  const float budget = world.BudgetScale();
  bool anyLayerStillRunning = false;

  for (std::uint32_t l = 0U; l < effect.layerCount; ++l) {
    if (AdvanceSingleEmitterLayer(world, slotIdx, em, effect, l, dt, reducedFlash, budget)) {
      anyLayerStillRunning = true;
    }
  }
  if (!anyLayerStillRunning && em.duration > 0.0F && em.elapsed >= em.duration) {
    em.stopped = true;
  }
}

void StepSingleEmitterSlot(ParticleWorld& world, const std::uint16_t slotIdx, ParticleWorld::EmitterSlot& em,
                           const float simDt, const float unscaledDt) noexcept {
  if (!em.inUse) {
    return;
  }
  if (em.stopped) {
    if (em.activeParticles == 0U) {
      world.ReclaimEmitterSlot(slotIdx);
    }
    return;
  }
  if (em.paused) {
    return;
  }
  const ParticleEffectDef* effect = world.Effects().GetEffect(em.effectId);
  if (effect == nullptr) {
    em.stopped = true;
    if (em.activeParticles == 0U) {
      world.ReclaimEmitterSlot(slotIdx);
    }
    return;
  }
  const float dt = SelectClockDt(world, effect->clock, em.studioPreview, simDt, unscaledDt);
  if (dt > 0.0F) {
    AdvanceEmitterContinuousLayers(world, slotIdx, em, *effect, dt);
  }
}

void StepEmittersSerial(ParticleWorld& world, const float simDt, const float unscaledDt) noexcept {
  auto& emitters = world.Emitters();
  const auto& activeSlots = world.ActiveEmitterSlots();
  for (std::size_t idx = activeSlots.size(); idx > 0U;) {
    --idx;
    if (idx >= activeSlots.size()) {
      continue;
    }
    const std::uint16_t slotIdx = activeSlots[idx];
    StepSingleEmitterSlot(world, slotIdx, emitters[slotIdx], simDt, unscaledDt);
  }
}

void AdvanceAgePass(ParticleBlock2D& blk, const std::uint16_t count, const float dt) noexcept {
  for (std::uint16_t i = 0U; i < count; ++i) {
    blk.t[i] += dt * blk.invLife[i];
  }
}

void ApplyGravityAndDragPass(ParticleBlock2D& blk, const std::uint16_t count, const EmitterLayerDef& layer,
                             const std::uint32_t mask, const float dt) noexcept {
  if ((mask & LayerFeatureMask::kGravity) != 0U) {
    const float dvx = layer.gravityX * dt;
    const float dvy = layer.gravityY * dt;
    for (std::uint16_t i = 0U; i < count; ++i) {
      blk.vx[i] += dvx;
      blk.vy[i] += dvy;
    }
  }
  if ((mask & LayerFeatureMask::kDrag) != 0U) {
    const float damp = std::exp(-layer.drag * dt);
    for (std::uint16_t i = 0U; i < count; ++i) {
      blk.vx[i] *= damp;
      blk.vy[i] *= damp;
    }
  }
}

void ApplySingleAttractor(ParticleBlock2D& blk, const std::uint16_t count, const AttractorSnapshot& attr,
                          const float dt) noexcept {
  const bool hasRadius = attr.radius > 0.0F;
  const float radSq = attr.radius * attr.radius;
  for (std::uint16_t i = 0U; i < count; ++i) {
    const float dx = attr.x - blk.x[i];
    const float dy = attr.y - blk.y[i];
    const float distSq = (dx * dx) + (dy * dy);
    if (!std::isfinite(distSq)) {
      continue;
    }
    if (attr.killRadiusSq > 0.0F && distSq <= attr.killRadiusSq) {
      blk.t[i] = kKillAgeMarker;
      continue;
    }
    if (hasRadius && distSq >= radSq) {
      continue;
    }
    const float safeDistSq = std::max(kMinDistSq, distSq);
    const float invDist = 1.0F / std::sqrt(safeDistSq);
    const float dist = safeDistSq * invDist;
    const float falloff = hasRadius ? std::max(0.0F, 1.0F - (dist * attr.invRadius)) : 1.0F;
    const float nx = dx * invDist;
    const float ny = dy * invDist;
    const float radialAccel = attr.strength * falloff * dt;
    const float tangAccel = attr.tangentStrength * falloff * dt;
    blk.vx[i] += (nx * radialAccel) - (ny * tangAccel);
    blk.vy[i] += (ny * radialAccel) + (nx * tangAccel);
  }
}

void ApplyAttractorsPass(ParticleBlock2D& blk, const std::uint16_t count, const std::uint32_t layerMask,
                         const AttractorSnapshot* attrs, const std::uint32_t attrCount, const float dt) noexcept {
  for (std::uint32_t a = 0U; a < attrCount; ++a) {
    if ((attrs[a].channelMask & layerMask) != 0U) {
      ApplySingleAttractor(blk, count, attrs[a], dt);
    }
  }
}

void IntegratePositionPass(ParticleBlock2D& blk, const std::uint16_t count, const EmitterLayerDef& layer,
                           const std::uint32_t mask, const float dt) noexcept {
  if ((mask & LayerFeatureMask::kSpeedCurve) != 0U) {
    for (std::uint16_t i = 0U; i < count; ++i) {
      const float mult = layer.speedLut.Sample(blk.t[i]) * dt;
      blk.x[i] += blk.vx[i] * mult;
      blk.y[i] += blk.vy[i] * mult;
    }
    return;
  }
  for (std::uint16_t i = 0U; i < count; ++i) {
    blk.x[i] += blk.vx[i] * dt;
    blk.y[i] += blk.vy[i] * dt;
  }
}

void IntegrateRotationPass(ParticleBlock2D& blk, const std::uint16_t count, const EmitterLayerDef& layer,
                           const std::uint32_t mask, const float dt) noexcept {
  if ((mask & LayerFeatureMask::kRotCurve) != 0U) {
    for (std::uint16_t i = 0U; i < count; ++i) {
      blk.rot[i] += blk.angVel[i] * layer.rotLut.Sample(blk.t[i]) * dt;
    }
    return;
  }
  if ((mask & LayerFeatureMask::kRotation) != 0U) {
    for (std::uint16_t i = 0U; i < count; ++i) {
      blk.rot[i] += blk.angVel[i] * dt;
    }
  }
}

void IntegrateHeightPass(ParticleBlock2D& blk, ParticleBlockHeight& hBlk, const std::uint16_t count,
                         const EmitterLayerDef& layer, const float dt) noexcept {
  const float dvz = layer.gravityZ * dt;
  const float restitution = layer.restitution;
  const float friction = layer.groundFriction;
  for (std::uint16_t i = 0U; i < count; ++i) {
    float vz = hBlk.vz[i] + dvz;
    float z = hBlk.z[i] + (vz * dt);
    if (z <= 0.0F) {
      z = 0.0F;
      if (vz < 0.0F) {
        vz = -vz * restitution;
        blk.vx[i] *= friction;
        blk.vy[i] *= friction;
      }
    }
    hBlk.z[i] = z;
    hBlk.vz[i] = vz;
  }
}

void CopyParticleSlot(ParticleBlock2D& blk, ParticleBlockHeight* hBlk, const std::uint16_t src,
                      const std::uint16_t dst) noexcept {
  blk.x[dst] = blk.x[src];
  blk.y[dst] = blk.y[src];
  blk.vx[dst] = blk.vx[src];
  blk.vy[dst] = blk.vy[src];
  blk.t[dst] = blk.t[src];
  blk.invLife[dst] = blk.invLife[src];
  blk.rot[dst] = blk.rot[src];
  blk.angVel[dst] = blk.angVel[src];
  blk.packedMeta[dst] = blk.packedMeta[src];
  if (hBlk != nullptr) {
    hBlk->z[dst] = hBlk->z[src];
    hBlk->vz[dst] = hBlk->vz[src];
  }
}

[[nodiscard]] std::uint16_t CompactExpiredParticles(ParticleBlock2D& blk, ParticleBlockHeight* hBlk,
                                                    std::uint16_t count) noexcept {
  std::uint16_t i = 0U;
  while (i < count) {
    // Reap both expired (t >= 1.0F) and NaN-aged particles.
    if (!(blk.t[i] < 1.0F)) {
      --count;
      if (i < count) {
        CopyParticleSlot(blk, hBlk, count, i);
      }
      continue;
    }
    ++i;
  }
  return count;
}

void StepSingleBlock(ParticleWorld& world, const std::uint16_t blockIdx, const AttractorSnapshot* attrs,
                     const std::uint32_t attrCount, const float simDt, const float unscaledDt) noexcept {
  ParticleWorld::BlockHeader& hdr = world.Headers()[blockIdx];
  const std::uint16_t oldCount = hdr.count;
  if (oldCount == 0U) {
    world.BlockRemovedCounts()[blockIdx] = 0U;
    return;
  }

  const ParticleEffectDef* effect = world.Effects().GetEffect(hdr.effectId);
  if (effect == nullptr || hdr.layerIdx >= effect->layerCount) {
    hdr.count = 0U;
    world.BlockRemovedCounts()[blockIdx] = oldCount;
    return;
  }

  const float dt = SelectClockDt(world, hdr.clock, hdr.isStudioPreview, simDt, unscaledDt);
  if (dt <= 0.0F) {
    world.BlockRemovedCounts()[blockIdx] = 0U;
    return;
  }

  const EmitterLayerDef& layer = effect->layers[hdr.layerIdx];
  const std::uint32_t mask = layer.featureMask;
  ParticleBlock2D& blk = world.Blocks2D()[blockIdx];
  ParticleBlockHeight* hBlk =
      (hdr.heightBlockIdx != ParticleWorld::kInvalidBlock) ? &world.BlocksHeight()[hdr.heightBlockIdx] : nullptr;

  AdvanceAgePass(blk, oldCount, dt);
  ApplyGravityAndDragPass(blk, oldCount, layer, mask, dt);
  if ((mask & LayerFeatureMask::kAttractors) != 0U && attrCount > 0U) {
    ApplyAttractorsPass(blk, oldCount, layer.attractorMask, attrs, attrCount, dt);
  }
  IntegratePositionPass(blk, oldCount, layer, mask, dt);
  IntegrateRotationPass(blk, oldCount, layer, mask, dt);
  if ((mask & LayerFeatureMask::kHeight25D) != 0U && hBlk != nullptr) {
    IntegrateHeightPass(blk, *hBlk, oldCount, layer, dt);
  }

  const std::uint16_t newCount = CompactExpiredParticles(blk, hBlk, oldCount);
  hdr.count = newCount;
  world.BlockRemovedCounts()[blockIdx] = static_cast<std::uint16_t>(oldCount - newCount);
}

void CleanupCompactedBlocks(ParticleWorld& world) noexcept {
  auto& active = world.ActiveBlocks();
  std::size_t i = 0U;
  while (i < active.size()) {
    const std::uint16_t blockIdx = active[i];
    const std::uint16_t removed = world.BlockRemovedCounts()[blockIdx];
    world.BlockRemovedCounts()[blockIdx] = 0U;
    if (removed > 0U) {
      world.ApplyBlockRemovedCount(blockIdx, removed);
    }
    if (world.Headers()[blockIdx].count == 0U) {
      world.ReleaseBlock(blockIdx);
      continue;
    }
    ++i;
  }

  auto& emitters = world.Emitters();
  const auto& activeSlots = world.ActiveEmitterSlots();
  for (std::size_t idx = activeSlots.size(); idx > 0U;) {
    --idx;
    if (idx >= activeSlots.size()) {
      continue;
    }
    const std::uint16_t slotIdx = activeSlots[idx];
    if (emitters[slotIdx].inUse && emitters[slotIdx].stopped && emitters[slotIdx].activeParticles == 0U) {
      world.ReclaimEmitterSlot(slotIdx);
    }
  }
}

}  // namespace

void StepWithClocks(ParticleWorld& world, const float simDt, const float unscaledDt, ThreadPool* pool) {
  const Uint64 startNs = SDL_GetTicksNS();
  const float safeSimDt = SanitizeDt(simDt);
  const float safeUnscaledDt = SanitizeDt(unscaledDt);

  // Phase A: Serial drain of concurrent bursts, delayed bursts, and continuous emitter spawns.
  static_cast<void>(world.DrainPendingBursts());
  static_cast<void>(world.StepDelayedBursts(safeSimDt, safeUnscaledDt));
  StepEmittersSerial(world, safeSimDt, safeUnscaledDt);

  // Phase B: Two-pass branchless integration & compaction over active blocks.
  const std::size_t blockCount = world.ActiveBlocks().size();
  if (blockCount > 0U) {
    std::array<AttractorSnapshot, ParticleWorld::kMaxAttractors> attrBuf{};
    const std::uint32_t attrCount = CollectActiveAttractors(world, attrBuf);
    const auto* activeData = world.ActiveBlocks().data();
    const auto* attrsPtr = attrBuf.data();

    const bool useParallel =
        (pool != nullptr) && !ThreadPool::IsForceSerial() && (blockCount >= kParallelBlockThreshold);
    if (useParallel) {
      ThreadPool::ParallelChunks(
          blockCount, [&world, activeData, attrsPtr, attrCount, safeSimDt, safeUnscaledDt](
                          const std::size_t /*batchIdx*/, const std::size_t begin, const std::size_t end) {
            for (std::size_t idx = begin; idx < end; ++idx) {
              StepSingleBlock(world, activeData[idx], attrsPtr, attrCount, safeSimDt, safeUnscaledDt);
            }
          });
    } else {
      for (std::size_t idx = 0U; idx < blockCount; ++idx) {
        StepSingleBlock(world, activeData[idx], attrsPtr, attrCount, safeSimDt, safeUnscaledDt);
      }
    }

    // Phase C: Serial post-pass count update, empty block reclamation, and emitter auto-reclaim.
    CleanupCompactedBlocks(world);
  }

  const Uint64 endNs = SDL_GetTicksNS();
  world.RecordSimTelemetry(static_cast<double>(endNs - startNs) * 1e-3);
}

void StepParticleWorld(ParticleWorld& world, Registry& registry, AssetManager* assets, MaterialRegistry* materials,
                       const ContextFacade& context) {
  world.RefreshTextures(assets);
  world.RefreshMaterials(materials);
  world.SyncAttachments(registry);

  const auto* timing = registry.TryGet<FrameTimingState>();
  const auto* gameCfg = registry.TryGet<GameConfig>();
  const bool enginePaused =
      (gameCfg != nullptr && gameCfg->GetEngineOptions().isPaused && !gameCfg->GetEngineOptions().stepFrame);

  const float rawSimClock = (timing != nullptr) ? timing->simClockDt : context.GetDeltaTime();
  const float simDt = (context.IsPaused() || enginePaused) ? 0.0F : rawSimClock;
  const float rawFrameDt = (timing != nullptr && timing->frameDt > 0.0F) ? timing->frameDt : context.GetDeltaTime();

  StepWithClocks(world, simDt, rawFrameDt, &ThreadPool::Instance());
}

}  // namespace octarine::particles
