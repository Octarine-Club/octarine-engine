#include "Systems/Particles/ParticleWorld.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include "AssetManager/AssetManager.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/PositionComponent.h"
#include "ECS/Query.h"
#include "ECS/Registry.h"
#include "General/Logger.h"
#include "Renderer/MaterialRegistry.h"

namespace octarine::particles {

struct ParticleWorld::AttachmentQueryHolder {
  const Registry* boundRegistry = nullptr;
  std::unique_ptr<ComponentQuery<ParticleEmitterAttachment>> query{};
};

namespace {

constexpr float kTwoPi = 6.28318530717958647692F;
constexpr float kMinLifetimeSec = 1e-4F;
constexpr float kColorEps = 1e-4F;
constexpr float kBurstCoalesceYEps = 1.0F;

[[nodiscard]] bool SameColor(const SDL_FColor a, const SDL_FColor b) noexcept {
  return std::abs(a.r - b.r) <= kColorEps && std::abs(a.g - b.g) <= kColorEps && std::abs(a.b - b.b) <= kColorEps &&
         std::abs(a.a - b.a) <= kColorEps;
}

[[nodiscard]] std::uint32_t ComputeScaledCount(const std::uint32_t baseCount, const float scaleFactor) noexcept {
  if (baseCount == 0U || !std::isfinite(scaleFactor) || scaleFactor <= 0.0F) {
    return 0U;
  }
  const double scaled = static_cast<double>(baseCount) * static_cast<double>(scaleFactor);
  if (!std::isfinite(scaled) || scaled <= 0.0) {
    return 0U;
  }
  if (scaled < 1.0) {
    return 1U;
  }
  constexpr auto kMaxAllowed = static_cast<double>(ParticleWorld::kMaxBlockCount * ParticleWorld::kBlockSize);
  return static_cast<std::uint32_t>(std::lround(std::min(scaled, kMaxAllowed)));
}

[[nodiscard]] bool CanReuseEmitterHead(const ParticleWorld::BlockHeader& hdr, const ParticleEffectDef& effect,
                                       const EmitterLayerDef& layer, const std::int32_t renderLayer, const float scale,
                                       const std::uint8_t clipId, const bool isFixed,
                                       const bool isStudioPreview) noexcept {
  const bool hasHeightBlock = hdr.heightBlockIdx != ParticleWorld::kInvalidBlock;
  return hdr.count < ParticleWorld::kBlockSize && hdr.renderLayer == renderLayer && hdr.clipId == clipId &&
         hdr.isFixed == isFixed && hdr.isStudioPreview == isStudioPreview && hdr.clock == effect.clock &&
         hasHeightBlock == layer.hasHeight && std::abs(hdr.scale - scale) <= kColorEps;
}

[[nodiscard]] bool CanCoalesceBurstBlock(const ParticleWorld::BlockHeader& hdr, const EffectId effectId,
                                         const std::uint16_t layerIdx, const bool needsHeight,
                                         const std::int32_t renderLayer, const SDL_FColor tint, const float scale,
                                         const float originY, const std::uint8_t clipId, const bool isFixed,
                                         const bool isStudioPreview) noexcept {
  const bool hasHeightBlock = hdr.heightBlockIdx != ParticleWorld::kInvalidBlock;
  return hdr.emitterSlot == ParticleWorld::kInvalidEmitter && hdr.effectId == effectId && hdr.layerIdx == layerIdx &&
         hdr.renderLayer == renderLayer && hdr.clipId == clipId && hdr.isFixed == isFixed &&
         hdr.isStudioPreview == isStudioPreview && hasHeightBlock == needsHeight &&
         hdr.count < ParticleWorld::kBlockSize && SameColor(hdr.tint, tint) &&
         std::abs(hdr.scale - scale) <= kColorEps && std::abs(hdr.sortAnchorY - originY) <= kBurstCoalesceYEps;
}

struct SpawnPointAndDir {
  float x = 0.0F;
  float y = 0.0F;
  float dirRad = 0.0F;
};

[[nodiscard]] SpawnPointAndDir SamplePointOrCircle(ParticleWorld& world, const EmitterLayerDef& layer,
                                                   const float originX, const float originY, const float baseRot,
                                                   const float scale, const float radiusOverride) noexcept {
  const float rawRadius = (radiusOverride >= 0.0F) ? radiusOverride : layer.shapeRadius;
  const float radius = std::max(0.0F, rawRadius * scale);
  if (layer.shapeType == EmitShapeType::Point || radius <= 0.0F) {
    const float dir = world.NextRange(layer.angleRad.min, layer.angleRad.max) + baseRot;
    return SpawnPointAndDir{originX, originY, dir};
  }
  const float theta = world.NextFloat01() * kTwoPi;
  const float r = std::sqrt(world.NextFloat01()) * radius;
  const float dir = layer.emitOutward ? theta : (world.NextRange(layer.angleRad.min, layer.angleRad.max) + baseRot);
  return SpawnPointAndDir{originX + (std::cos(theta) * r), originY + (std::sin(theta) * r), dir};
}

[[nodiscard]] SpawnPointAndDir SampleRing(ParticleWorld& world, const EmitterLayerDef& layer, const float originX,
                                          const float originY, const float baseRot, const float scale,
                                          const float radiusOverride) noexcept {
  const float rawOuter = (radiusOverride >= 0.0F) ? radiusOverride : layer.shapeRadius;
  const float outerR = std::max(0.0F, rawOuter * scale);
  const float innerR = std::clamp(layer.shapeInnerRadius * scale, 0.0F, outerR);
  const float theta = world.NextFloat01() * kTwoPi;
  float r = outerR;
  if (innerR > 0.0F && outerR > innerR) {
    const float innerSq = innerR * innerR;
    const float outerSq = outerR * outerR;
    r = std::sqrt(innerSq + (world.NextFloat01() * (outerSq - innerSq)));
  }
  const float dir = layer.emitOutward ? theta : (world.NextRange(layer.angleRad.min, layer.angleRad.max) + baseRot);
  return SpawnPointAndDir{originX + (std::cos(theta) * r), originY + (std::sin(theta) * r), dir};
}

[[nodiscard]] SpawnPointAndDir SampleBoxOrLine(ParticleWorld& world, const EmitterLayerDef& layer, const float originX,
                                               const float originY, const float baseRot, const float scale) noexcept {
  const float lx = (world.NextFloat01() - 0.5F) * layer.shapeWidth * scale;
  const float ly =
      (layer.shapeType == EmitShapeType::Box) ? ((world.NextFloat01() - 0.5F) * layer.shapeHeight * scale) : 0.0F;
  const float c = std::cos(baseRot);
  const float s = std::sin(baseRot);
  const float wx = originX + ((lx * c) - (ly * s));
  const float wy = originY + ((lx * s) + (ly * c));
  const float dir = world.NextRange(layer.angleRad.min, layer.angleRad.max) + baseRot;
  return SpawnPointAndDir{wx, wy, dir};
}

[[nodiscard]] SpawnPointAndDir SampleCone(ParticleWorld& world, const EmitterLayerDef& layer, const float originX,
                                          const float originY, const float baseRot, const float scale,
                                          const float radiusOverride) noexcept {
  const float spread = std::max(0.0F, layer.shapeAngleSpread);
  const float dir = baseRot + world.NextRange(-spread, spread);
  const float rawRadius = (radiusOverride >= 0.0F) ? radiusOverride : layer.shapeRadius;
  const float radius = std::max(0.0F, rawRadius * scale);
  if (radius <= 0.0F) {
    return SpawnPointAndDir{originX, originY, dir};
  }
  const float r = world.NextFloat01() * radius;
  return SpawnPointAndDir{originX + (std::cos(dir) * r), originY + (std::sin(dir) * r), dir};
}

[[nodiscard]] SpawnPointAndDir SampleEmitShape(ParticleWorld& world, const EmitterLayerDef& layer, const float originX,
                                               const float originY, const float baseRot, const float scale,
                                               const float radiusOverride) noexcept {
  switch (layer.shapeType) {
    case EmitShapeType::Ring:
      return SampleRing(world, layer, originX, originY, baseRot, scale, radiusOverride);
    case EmitShapeType::Box:
    case EmitShapeType::Line:
      return SampleBoxOrLine(world, layer, originX, originY, baseRot, scale);
    case EmitShapeType::Cone:
      return SampleCone(world, layer, originX, originY, baseRot, scale, radiusOverride);
    case EmitShapeType::Point:
    case EmitShapeType::Circle:
    default:
      return SamplePointOrCircle(world, layer, originX, originY, baseRot, scale, radiusOverride);
  }
}

void UpdateTextureSlotFromAssets(ParticleWorld::TextureSlot& slot, AssetManager* assets, const std::uint64_t gen) {
  slot.generation = gen;
  slot.uvRect = UvRect{0.0F, 0.0F, 1.0F, 1.0F};
  if (assets == nullptr || slot.assetId.empty()) {
    slot.texture = nullptr;
    return;
  }
  SDL_Texture* tex = assets->GetTexture(slot.assetId);
  slot.texture = tex;
  if (tex == nullptr) {
    return;
  }
  float texW = 0.0F;
  float texH = 0.0F;
  if (!SDL_GetTextureSize(tex, &texW, &texH) || texW <= 0.0F || texH <= 0.0F) {
    return;
  }
  if (const auto slice = assets->GetAtlasSlice(slot.assetId); slice.has_value()) {
    slot.uvRect = UvRect{
        slice->x / texW,
        slice->y / texH,
        (slice->x + slice->w) / texW,
        (slice->y + slice->h) / texH,
    };
  }
}

struct SharedQuadIndexTable {
  std::array<int, ParticleWorld::kMaxBatchIndices> indices{};

  SharedQuadIndexTable() noexcept {
    for (int q = 0; q < ParticleWorld::kMaxBatchQuads; ++q) {
      const int baseV = q * 4;
      const std::size_t baseI = static_cast<std::size_t>(q) * 6U;
      indices[baseI + 0U] = baseV + 0;
      indices[baseI + 1U] = baseV + 1;
      indices[baseI + 2U] = baseV + 2;
      indices[baseI + 3U] = baseV + 2;
      indices[baseI + 4U] = baseV + 3;
      indices[baseI + 5U] = baseV + 0;
    }
  }
};

}  // namespace

const std::array<int, ParticleWorld::kMaxBatchIndices>& ParticleWorld::SharedQuadIndices() noexcept {
  static const SharedQuadIndexTable kTable{};
  return kTable.indices;
}

ParticleWorld::ParticleWorld(const std::uint32_t maxBlocks, const std::uint32_t maxHeightBlocks) {
  const std::uint32_t clampedBlocks = std::clamp(maxBlocks, 1U, kMaxBlockCount);
  const std::uint32_t clampedHeight = std::clamp(maxHeightBlocks, 1U, kMaxBlockCount);
  AllocateArenas(clampedBlocks, clampedHeight);
}

ParticleWorld::~ParticleWorld() = default;

ParticleWorld::ParticleWorld(ParticleWorld&& other) noexcept
    : effects_(std::move(other.effects_)),
      maxBlockCount_(other.maxBlockCount_),
      maxHeightBlockCount_(other.maxHeightBlockCount_),
      maxActiveCap_(other.maxActiveCap_),
      activeParticleCount_(other.activeParticleCount_),
      activeEmitterCount_(other.activeEmitterCount_),
      rngState_(other.rngState_),
      blocks2D_(std::move(other.blocks2D_)),
      blocksHeight_(std::move(other.blocksHeight_)),
      headers_(std::move(other.headers_)),
      blockRemovedCounts_(std::move(other.blockRemovedCounts_)),
      freeBlocks_(std::move(other.freeBlocks_)),
      freeHeightBlocks_(std::move(other.freeHeightBlocks_)),
      activeBlocks_(std::move(other.activeBlocks_)),
      renderBlockRefs_(std::move(other.renderBlockRefs_)),
      emitters_(std::move(other.emitters_)),
      freeEmitterSlots_(std::move(other.freeEmitterSlots_)),
      activeEmitterSlots_(std::move(other.activeEmitterSlots_)),
      attractors_(std::move(other.attractors_)),
      freeAttractorSlots_(std::move(other.freeAttractorSlots_)),
      pendingBursts_(std::move(other.pendingBursts_)),
      delayedBursts_(std::move(other.delayedBursts_)),
      writeCursor_(other.writeCursor_.load(std::memory_order_relaxed)),
      droppedBursts_(other.droppedBursts_.load(std::memory_order_relaxed)),
      vertexScratch_(std::move(other.vertexScratch_)),
      desiredVertexQuads_(other.desiredVertexQuads_),
      delayedBurstCount_(other.delayedBurstCount_),
      textureSlots_(std::move(other.textureSlots_)),
      textureSlotCount_(other.textureSlotCount_),
      lastTextureGeneration_(other.lastTextureGeneration_),
      lastEffectGenForTex_(other.lastEffectGenForTex_),
      warnedTextureSlotsFull_(other.warnedTextureSlotsFull_),
      namedMaterials_(std::move(other.namedMaterials_)),
      lastEffectGenForMat_(other.lastEffectGenForMat_),
      materialMapVersion_(other.materialMapVersion_),
      lastMaterialMapVersion_(other.lastMaterialMapVersion_),
      visibilityFn_(other.visibilityFn_),
      visibilityUserData_(other.visibilityUserData_),
      budgetScale_(other.budgetScale_),
      studioPreviewDt_(other.studioPreviewDt_),
      lastSimUs_(other.lastSimUs_),
      lastRenderUs_(other.lastRenderUs_),
      lastBatchCount_(other.lastBatchCount_),
      droppedQuads_(other.droppedQuads_),
      qualityTier_(other.qualityTier_),
      reducedFlash_(other.reducedFlash_),
      studioPreviewClockActive_(other.studioPreviewClockActive_),
      attachmentQuery_(std::move(other.attachmentQuery_)) {}

ParticleWorld& ParticleWorld::operator=(ParticleWorld&& other) noexcept {
  if (this != &other) {
    effects_ = std::move(other.effects_);
    maxBlockCount_ = other.maxBlockCount_;
    maxHeightBlockCount_ = other.maxHeightBlockCount_;
    maxActiveCap_ = other.maxActiveCap_;
    activeParticleCount_ = other.activeParticleCount_;
    activeEmitterCount_ = other.activeEmitterCount_;
    rngState_ = other.rngState_;
    blocks2D_ = std::move(other.blocks2D_);
    blocksHeight_ = std::move(other.blocksHeight_);
    headers_ = std::move(other.headers_);
    blockRemovedCounts_ = std::move(other.blockRemovedCounts_);
    freeBlocks_ = std::move(other.freeBlocks_);
    freeHeightBlocks_ = std::move(other.freeHeightBlocks_);
    activeBlocks_ = std::move(other.activeBlocks_);
    renderBlockRefs_ = std::move(other.renderBlockRefs_);
    emitters_ = std::move(other.emitters_);
    freeEmitterSlots_ = std::move(other.freeEmitterSlots_);
    activeEmitterSlots_ = std::move(other.activeEmitterSlots_);
    attractors_ = std::move(other.attractors_);
    freeAttractorSlots_ = std::move(other.freeAttractorSlots_);
    pendingBursts_ = std::move(other.pendingBursts_);
    delayedBursts_ = std::move(other.delayedBursts_);
    writeCursor_.store(other.writeCursor_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    droppedBursts_.store(other.droppedBursts_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    vertexScratch_ = std::move(other.vertexScratch_);
    desiredVertexQuads_ = other.desiredVertexQuads_;
    delayedBurstCount_ = other.delayedBurstCount_;
    textureSlots_ = std::move(other.textureSlots_);
    textureSlotCount_ = other.textureSlotCount_;
    lastTextureGeneration_ = other.lastTextureGeneration_;
    lastEffectGenForTex_ = other.lastEffectGenForTex_;
    warnedTextureSlotsFull_ = other.warnedTextureSlotsFull_;
    namedMaterials_ = std::move(other.namedMaterials_);
    lastEffectGenForMat_ = other.lastEffectGenForMat_;
    materialMapVersion_ = other.materialMapVersion_;
    lastMaterialMapVersion_ = other.lastMaterialMapVersion_;
    visibilityFn_ = other.visibilityFn_;
    visibilityUserData_ = other.visibilityUserData_;
    budgetScale_ = other.budgetScale_;
    studioPreviewDt_ = other.studioPreviewDt_;
    lastSimUs_ = other.lastSimUs_;
    lastRenderUs_ = other.lastRenderUs_;
    lastBatchCount_ = other.lastBatchCount_;
    droppedQuads_ = other.droppedQuads_;
    qualityTier_ = other.qualityTier_;
    reducedFlash_ = other.reducedFlash_;
    studioPreviewClockActive_ = other.studioPreviewClockActive_;
    attachmentQuery_ = std::move(other.attachmentQuery_);
  }
  return *this;
}

void ParticleWorld::AllocateArenas(const std::uint32_t maxBlocks, const std::uint32_t maxHeightBlocks) {
  maxBlockCount_ = maxBlocks;
  maxHeightBlockCount_ = maxHeightBlocks;
  maxActiveCap_ = maxBlockCount_ * kBlockSize;

  // Start blocks2D_ at min(maxBlocks, kInitialBlockCount) (64 blocks = 16,384 particles, ~0.56 MiB)
  // and grow cleanly on demand up to maxBlockCount_ in AcquireBlock().
  const std::uint32_t initialBlocks = std::min(maxBlockCount_, kInitialBlockCount);
  const std::uint32_t targetBlocks =
      std::min(maxBlockCount_, std::max<std::uint32_t>(static_cast<std::uint32_t>(blocks2D_.size()), initialBlocks));
  if (blocks2D_.size() != targetBlocks) {
    blocks2D_.reserve(targetBlocks);
    blocks2D_.resize(targetBlocks);
  }
  blocksHeight_.resize(maxHeightBlockCount_);
  headers_.assign(maxBlockCount_, BlockHeader{});
  blockRemovedCounts_.assign(maxBlockCount_, 0U);

  freeBlocks_.ResetCapacity(maxBlockCount_);
  for (std::uint32_t i = targetBlocks; i > 0U; --i) {
    freeBlocks_.push_back(static_cast<std::uint16_t>(i - 1U));
  }

  freeHeightBlocks_.ResetCapacity(maxHeightBlockCount_);
  for (std::uint32_t i = maxHeightBlockCount_; i > 0U; --i) {
    freeHeightBlocks_.push_back(static_cast<std::uint16_t>(i - 1U));
  }

  activeBlocks_.ResetCapacity(maxBlockCount_);
  renderBlockRefs_.clear();
  renderBlockRefs_.reserve(static_cast<std::size_t>(maxBlockCount_) * 2U);

  emitters_.resize(kMaxEmitters);
  freeEmitterSlots_.ResetCapacity(kMaxEmitters);
  activeEmitterSlots_.ResetCapacity(kMaxEmitters);
  for (std::uint32_t i = kMaxEmitters; i > 0U; --i) {
    EmitterSlot& slot = emitters_[i - 1U];
    const std::uint32_t nextGen = (slot.generation + 1U == 0U) ? 1U : (slot.generation + 1U);
    slot = EmitterSlot{};
    slot.generation = nextGen;
    slot.layerHeadBlocks.fill(kInvalidBlock);
    freeEmitterSlots_.push_back(static_cast<std::uint16_t>(i - 1U));
  }

  attractors_.resize(kMaxAttractors);
  freeAttractorSlots_.ResetCapacity(kMaxAttractors);
  for (std::uint32_t i = kMaxAttractors; i > 0U; --i) {
    AttractorSlot& slot = attractors_[i - 1U];
    const std::uint32_t nextGen = (slot.generation + 1U == 0U) ? 1U : (slot.generation + 1U);
    slot = AttractorSlot{};
    slot.generation = nextGen;
    freeAttractorSlots_.push_back(static_cast<std::uint16_t>(i - 1U));
  }

  if (pendingBursts_.size() != kMaxPendingBursts) {
    pendingBursts_.resize(kMaxPendingBursts);
  }
  if (delayedBursts_.size() != kMaxDelayedBursts) {
    delayedBursts_.resize(kMaxDelayedBursts);
  }
  if (textureSlots_.size() != kMaxTextureSlots) {
    textureSlots_.resize(kMaxTextureSlots);
  }

  // Keep vertexScratch_ truly lazy: 0 capacity at construction and never reallocated mid-frame
  // during SetMaxActive so live RenderQueue batch pointers remain valid. Grown on demand in
  // kVertexScratchQuadIncrement steps at the start of RenderParticleWorld.
  desiredVertexQuads_ = std::max(kDefaultMaxQuads, maxActiveCap_ + (maxActiveCap_ / 4U));

  activeParticleCount_ = 0U;
  activeEmitterCount_ = 0U;
  delayedBurstCount_ = 0U;
  writeCursor_.store(0U, std::memory_order_relaxed);
  droppedBursts_.store(0U, std::memory_order_relaxed);
  droppedQuads_ = 0U;
}

bool ParticleWorld::GrowBlocks2D() noexcept {
  const auto oldCount = static_cast<std::uint32_t>(blocks2D_.size());
  if (oldCount >= maxBlockCount_) {
    return false;
  }
  const std::uint32_t newCount = std::min(maxBlockCount_, oldCount + kBlockGrowthIncrement);
  try {
    blocks2D_.reserve(newCount);
    blocks2D_.resize(newCount);
  } catch (...) {
    return false;
  }
  for (std::uint32_t i = newCount; i > oldCount; --i) {
    freeBlocks_.push_back(static_cast<std::uint16_t>(i - 1U));
  }
  return true;
}

namespace {

[[nodiscard]] std::uint64_t EstimateBlockVertexQuads(const ParticleWorld& world,
                                                     const ParticleWorld::BlockHeader& hdr) noexcept {
  constexpr std::uint64_t kHollowRingQuads = 16ULL;
  if (hdr.count == 0U) {
    return 0ULL;
  }
  const ParticleEffectDef* effect = world.Effects().GetEffect(hdr.effectId);
  if (effect == nullptr || hdr.layerIdx >= effect->layerCount) {
    return 0ULL;
  }
  const EmitterLayerDef& layer = effect->layers[hdr.layerIdx];
  if (!layer.IsActive() || (world.ReducedFlash() && layer.reducedFlash.disableLayer)) {
    return 0ULL;
  }
  const auto* texSlot = (layer.textureSlot != 0U) ? world.GetTextureSlot(layer.textureSlot) : nullptr;
  const bool hasTexture = (texSlot != nullptr) && (texSlot->texture != nullptr);
  const bool isHollowRing = (layer.renderMode == ParticleRenderMode::Ring) && (layer.materialId == 0U) && !hasTexture;
  std::uint64_t quadsPerParticle = isHollowRing ? kHollowRingQuads : 1ULL;
  if (hdr.heightBlockIdx != ParticleWorld::kInvalidBlock && layer.drawShadow) {
    quadsPerParticle += 1ULL;
  }
  return static_cast<std::uint64_t>(hdr.count) * quadsPerParticle;
}

}  // namespace

std::uint32_t ParticleWorld::EstimateRequiredVertexQuads() const noexcept {
  std::uint64_t requiredQuads = 0ULL;
  for (const std::uint16_t blockIdx : activeBlocks_) {
    requiredQuads += EstimateBlockVertexQuads(*this, headers_[blockIdx]);
  }
  return static_cast<std::uint32_t>(std::min<std::uint64_t>(requiredQuads, desiredVertexQuads_));
}

void ParticleWorld::EnsureVertexScratchCapacity(const std::uint32_t requiredQuads) {
  if (requiredQuads == 0U) {
    return;
  }
  const auto currentQuads = static_cast<std::uint32_t>(vertexScratch_.size() / 4U);
  if (currentQuads >= requiredQuads || currentQuads >= desiredVertexQuads_) {
    return;
  }
  const std::uint32_t clampedReq = std::min(requiredQuads, desiredVertexQuads_);
  const std::uint32_t roundedQuads =
      ((clampedReq + kVertexScratchQuadIncrement - 1U) / kVertexScratchQuadIncrement) * kVertexScratchQuadIncrement;
  const std::uint32_t targetQuads = std::min(roundedQuads, desiredVertexQuads_);
  if (targetQuads > currentQuads) {
    const std::size_t targetVerts = static_cast<std::size_t>(targetQuads) * 4U;
    vertexScratch_.reserve(targetVerts);
    vertexScratch_.resize(targetVerts);
  }
}

void ParticleWorld::EnsureVertexScratchCapacity() {
  const std::size_t desiredVerts = static_cast<std::size_t>(desiredVertexQuads_) * 4U;
  if (vertexScratch_.size() < desiredVerts) {
    vertexScratch_.reserve(desiredVerts);
    vertexScratch_.resize(desiredVerts);
  }
}

void ParticleWorld::SetSeed(const std::uint32_t seed) noexcept { rngState_ = (seed != 0U) ? seed : kDefaultSeed; }

std::uint32_t ParticleWorld::NextRandomU32() noexcept {
  std::uint32_t x = rngState_;
  x ^= x << 13U;
  x ^= x >> 17U;
  x ^= x << 5U;
  rngState_ = x;
  return x;
}

float ParticleWorld::NextFloat01() noexcept {
  constexpr float kInv24 = 1.0F / 16777216.0F;
  return static_cast<float>(NextRandomU32() >> 8U) * kInv24;
}

float ParticleWorld::NextRange(const float lo, const float hi) noexcept {
  if (hi <= lo) {
    return lo;
  }
  return lo + ((hi - lo) * NextFloat01());
}

void ParticleWorld::ClearActive() noexcept {
  for (const std::uint16_t blockIdx : activeBlocks_) {
    BlockHeader& hdr = headers_[blockIdx];
    if (hdr.heightBlockIdx != kInvalidBlock) {
      freeHeightBlocks_.push_back(hdr.heightBlockIdx);
    }
    hdr = BlockHeader{};
    freeBlocks_.push_back(blockIdx);
  }
  activeBlocks_.clear();
  activeParticleCount_ = 0U;

  freeEmitterSlots_.clear();
  activeEmitterSlots_.clear();
  for (std::uint32_t i = kMaxEmitters; i > 0U; --i) {
    EmitterSlot& slot = emitters_[i - 1U];
    const std::uint32_t nextGen = (slot.generation + 1U == 0U) ? 1U : (slot.generation + 1U);
    slot = EmitterSlot{};
    slot.generation = nextGen;
    slot.layerHeadBlocks.fill(kInvalidBlock);
    freeEmitterSlots_.push_back(static_cast<std::uint16_t>(i - 1U));
  }
  activeEmitterCount_ = 0U;
  delayedBurstCount_ = 0U;
  studioPreviewClockActive_ = false;
  studioPreviewDt_ = 0.0F;
  writeCursor_.store(0U, std::memory_order_relaxed);
}

void ParticleWorld::ClearAttractors() noexcept {
  freeAttractorSlots_.clear();
  for (std::uint32_t i = kMaxAttractors; i > 0U; --i) {
    AttractorSlot& slot = attractors_[i - 1U];
    const std::uint32_t nextGen = (slot.generation + 1U == 0U) ? 1U : (slot.generation + 1U);
    slot = AttractorSlot{};
    slot.generation = nextGen;
    freeAttractorSlots_.push_back(static_cast<std::uint16_t>(i - 1U));
  }
}

void ParticleWorld::SetBudgetScale(const float scale) noexcept {
  if (!std::isfinite(scale)) {
    return;
  }
  budgetScale_ = std::clamp(scale, 0.0F, 4.0F);
}

void ParticleWorld::SetQualityTier(const std::uint8_t tier) noexcept {
  qualityTier_ = std::min<std::uint8_t>(tier, 3U);
}

void ParticleWorld::SetMaxActive(const std::uint32_t maxParticles) {
  const std::uint32_t clampedParticles = std::clamp(maxParticles, kBlockSize, kMaxBlockCount * kBlockSize);
  const std::uint32_t neededBlocks = std::clamp((clampedParticles + kBlockSize - 1U) / kBlockSize, 1U, kMaxBlockCount);
  if (neededBlocks > maxBlockCount_) {
    const std::uint32_t heightBlocks = std::max(maxHeightBlockCount_, neededBlocks / 2U);
    AllocateArenas(neededBlocks, heightBlocks);
  }
  maxActiveCap_ = std::min(clampedParticles, maxBlockCount_ * kBlockSize);
}

void ParticleWorld::SetVertexScratchMaxQuadsForTest(const std::uint32_t maxQuads) {
  const std::uint32_t clamped = std::max<std::uint32_t>(1U, maxQuads);
  desiredVertexQuads_ = clamped;
  const std::size_t verts = static_cast<std::size_t>(clamped) * 4U;
  if (vertexScratch_.capacity() < verts) {
    vertexScratch_.reserve(verts);
  }
  vertexScratch_.resize(verts);
}

void ParticleWorld::ResetTelemetryCounters() noexcept {
  droppedBursts_.store(0U, std::memory_order_relaxed);
  droppedQuads_ = 0U;
  lastSimUs_ = 0.0;
  lastRenderUs_ = 0.0;
  lastBatchCount_ = 0U;
}

std::uint32_t ParticleWorld::ResolveOrInsertTextureSlot(const std::string_view assetId, AssetManager* assets) {
  if (assetId.empty()) {
    return 0U;
  }
  for (std::uint32_t i = 0U; i < textureSlotCount_; ++i) {
    if (textureSlots_[i].assetId == assetId) {
      return i + 1U;
    }
  }
  if (textureSlotCount_ >= kMaxTextureSlots) {
    if (!warnedTextureSlotsFull_) {
      warnedTextureSlotsFull_ = true;
      Logger::Warn("ParticleWorld: texture slot table reached kMaxTextureSlots (" + std::to_string(kMaxTextureSlots) +
                   "); falling back to untextured slot for '" + std::string(assetId) + "'.");
    }
    return 0U;
  }
  TextureSlot& slot = textureSlots_[textureSlotCount_];
  slot.assetId = std::string(assetId);
  const std::uint64_t gen = (assets != nullptr) ? assets->TextureGeneration() : 0ULL;
  UpdateTextureSlotFromAssets(slot, assets, gen);
  ++textureSlotCount_;
  return textureSlotCount_;
}

void ParticleWorld::RefreshTextures(AssetManager* assets) {
  if (assets == nullptr) {
    return;
  }
  const std::uint64_t texGen = assets->TextureGeneration();
  const std::uint64_t defGen = effects_.DefinitionGeneration();
  if (texGen == lastTextureGeneration_ && defGen == lastEffectGenForTex_) {
    return;
  }

  for (std::uint32_t i = 0U; i < textureSlotCount_; ++i) {
    UpdateTextureSlotFromAssets(textureSlots_[i], assets, texGen);
  }

  const std::uint32_t count = effects_.EffectCount();
  for (std::uint32_t idx = 1U; idx <= count; ++idx) {
    const EffectId id{idx};
    ParticleEffectDef* eff = effects_.GetEffectMutable(id);
    const EffectAuthoringData* auth = effects_.GetAuthoring(id);
    if (eff != nullptr && auth != nullptr) {
      RefreshEffectTextures(*eff, *auth, assets);
    }
  }

  lastTextureGeneration_ = texGen;
  lastEffectGenForTex_ = defGen;
}

void ParticleWorld::RefreshEffectTextures(ParticleEffectDef& eff, const EffectAuthoringData& auth,
                                          AssetManager* assets) {
  const std::uint32_t layerCount =
      std::min<std::uint32_t>(eff.layerCount, static_cast<std::uint32_t>(auth.layers.size()));
  for (std::uint32_t l = 0U; l < layerCount; ++l) {
    EmitterLayerDef& layer = eff.layers[l];
    const std::string& texId = auth.layers[l].textureAssetId;
    if (texId.empty()) {
      layer.textureSlot = 0U;
      continue;
    }
    const std::uint32_t slotIdx = ResolveOrInsertTextureSlot(texId, assets);
    layer.textureSlot = slotIdx;
    const TextureSlot* slot = GetTextureSlot(slotIdx);
    ParticleEffectRegistry::RebuildFlipbookUvs(layer, (slot != nullptr) ? slot->uvRect : UvRect{});
  }
}

void ParticleWorld::RegisterNamedMaterial(const std::string_view name, const std::uint8_t materialId) {
  if (name.empty()) {
    return;
  }
  namedMaterials_[std::string(name)] = materialId;
  ++materialMapVersion_;
}

std::uint8_t ParticleWorld::ResolveNamedMaterial(const std::string& matName, MaterialRegistry* materials) {
  if (const auto it = namedMaterials_.find(matName); it != namedMaterials_.end()) {
    if (materials->IsValidMaterial(it->second)) {
      return it->second;
    }
  }
  const auto shader = materials->FindShader(matName);
  if (shader == 0U) {
    return 0U;
  }
  const std::uint8_t created = materials->CreateMaterial(shader);
  if (created != 0U) {
    namedMaterials_[matName] = created;
  }
  return created;
}

bool ParticleWorld::HasStaleCachedMaterial(const MaterialRegistry* materials) const noexcept {
  return std::ranges::any_of(namedMaterials_, [materials](const auto& entry) noexcept {
    return entry.second != 0U && !materials->IsValidMaterial(entry.second);
  });
}

void ParticleWorld::RefreshMaterials(MaterialRegistry* materials) {
  if (materials == nullptr) {
    return;
  }
  const std::uint64_t defGen = effects_.DefinitionGeneration();
  const bool staleMaterial = HasStaleCachedMaterial(materials);
  if (!staleMaterial && defGen == lastEffectGenForMat_ && materialMapVersion_ == lastMaterialMapVersion_) {
    return;
  }

  const std::uint32_t count = effects_.EffectCount();
  for (std::uint32_t idx = 1U; idx <= count; ++idx) {
    const EffectId id{idx};
    ParticleEffectDef* eff = effects_.GetEffectMutable(id);
    const EffectAuthoringData* auth = effects_.GetAuthoring(id);
    if (eff == nullptr || auth == nullptr) {
      continue;
    }
    const std::uint32_t layerCount =
        std::min<std::uint32_t>(eff->layerCount, static_cast<std::uint32_t>(auth->layers.size()));
    for (std::uint32_t l = 0U; l < layerCount; ++l) {
      EmitterLayerDef& layer = eff->layers[l];
      const std::string& matName = auth->layers[l].materialName;
      if (!matName.empty()) {
        layer.materialId = ResolveNamedMaterial(matName, materials);
      } else if (layer.materialId != 0U && !materials->IsValidMaterial(layer.materialId)) {
        layer.materialId = 0U;
      }
    }
  }

  lastEffectGenForMat_ = defGen;
  lastMaterialMapVersion_ = materialMapVersion_;
}

const ParticleWorld::TextureSlot* ParticleWorld::GetTextureSlot(const std::uint32_t slotIndex) const noexcept {
  if (slotIndex == 0U || slotIndex > textureSlotCount_) {
    return nullptr;
  }
  return &textureSlots_[slotIndex - 1U];
}

void ParticleWorld::EnqueueBurst(const EffectId id, const BurstParams& params) noexcept {
  const std::uint32_t idx = writeCursor_.fetch_add(1U, std::memory_order_relaxed);
  if (idx < kMaxPendingBursts) {
    pendingBursts_[idx] = QueuedBurst{id, params};
  } else {
    droppedBursts_.fetch_add(1U, std::memory_order_relaxed);
  }
}

std::uint32_t ParticleWorld::DrainPendingBursts() noexcept {
  const std::uint32_t written = writeCursor_.exchange(0U, std::memory_order_acq_rel);
  const std::uint32_t count = std::min(written, kMaxPendingBursts);
  std::uint32_t totalSpawned = 0U;
  for (std::uint32_t i = 0U; i < count; ++i) {
    totalSpawned += Burst(pendingBursts_[i].effectId, pendingBursts_[i].params);
  }
  return totalSpawned;
}

std::uint16_t ParticleWorld::AcquireBlock(const EffectId effectId, const ParticleEffectDef& effect,
                                          const std::uint16_t layerIdx, const std::uint16_t emitterSlot,
                                          const std::int32_t renderLayer, const SDL_FColor tint, const float scale,
                                          const float originY, const std::uint8_t clipId, const bool isFixed,
                                          const bool isStudioPreview) noexcept {
  const EmitterLayerDef& layer = effect.layers[layerIdx];
  if (layer.hasHeight && freeHeightBlocks_.empty()) {
    return kInvalidBlock;
  }
  if (freeBlocks_.empty() && !GrowBlocks2D()) {
    return kInvalidBlock;
  }
  std::uint16_t heightBlockIdx = kInvalidBlock;
  if (layer.hasHeight) {
    heightBlockIdx = freeHeightBlocks_.back();
    freeHeightBlocks_.pop_back();
  }

  const std::uint16_t blockIdx = freeBlocks_.back();
  freeBlocks_.pop_back();

  BlockHeader& hdr = headers_[blockIdx];
  hdr = BlockHeader{};
  hdr.tint = tint;
  hdr.effectId = effectId;
  hdr.renderLayer = renderLayer;
  hdr.scale = scale;
  hdr.sortAnchorY = std::isfinite(originY) ? originY : 0.0F;
  hdr.layerIdx = layerIdx;
  hdr.emitterSlot = emitterSlot;
  hdr.count = 0U;
  hdr.nextBlockIdx = kInvalidBlock;
  hdr.heightBlockIdx = heightBlockIdx;
  hdr.activeListIdx = static_cast<std::uint16_t>(activeBlocks_.size());
  hdr.clipId = clipId;
  hdr.clock = effect.clock;
  hdr.isFixed = isFixed;
  hdr.inUse = true;
  hdr.isStudioPreview = isStudioPreview;

  if (emitterSlot != kInvalidEmitter) {
    EmitterSlot& em = emitters_[emitterSlot];
    hdr.nextBlockIdx = em.layerHeadBlocks[layerIdx];
    em.layerHeadBlocks[layerIdx] = blockIdx;
  }

  activeBlocks_.push_back(blockIdx);
  return blockIdx;
}

std::uint16_t ParticleWorld::FindOrAcquireBlock(const EffectId effectId, const ParticleEffectDef& effect,
                                                const std::uint16_t layerIdx, const std::uint16_t emitterSlot,
                                                const std::int32_t renderLayer, const SDL_FColor tint,
                                                const float scale, const float originY, const std::uint8_t clipId,
                                                const bool isFixed, const bool isStudioPreview) noexcept {
  const EmitterLayerDef& layer = effect.layers[layerIdx];
  if (emitterSlot != kInvalidEmitter) {
    const std::uint16_t head = emitters_[emitterSlot].layerHeadBlocks[layerIdx];
    if (head != kInvalidBlock &&
        CanReuseEmitterHead(headers_[head], effect, layer, renderLayer, scale, clipId, isFixed, isStudioPreview)) {
      headers_[head].sortAnchorY = std::isfinite(originY) ? originY : headers_[head].sortAnchorY;
      return head;
    }
    return AcquireBlock(effectId, effect, layerIdx, emitterSlot, renderLayer, tint, scale, originY, clipId, isFixed,
                        isStudioPreview);
  }

  // Coalesce recent one-shot bursts with matching block keys and close Y anchor.
  const std::size_t scanStart = (activeBlocks_.size() > 32U) ? (activeBlocks_.size() - 32U) : 0U;
  for (std::size_t i = activeBlocks_.size(); i > scanStart; --i) {
    const std::uint16_t idx = activeBlocks_[i - 1U];
    if (CanCoalesceBurstBlock(headers_[idx], effectId, layerIdx, layer.hasHeight, renderLayer, tint, scale, originY,
                              clipId, isFixed, isStudioPreview)) {
      return idx;
    }
  }
  return AcquireBlock(effectId, effect, layerIdx, kInvalidEmitter, renderLayer, tint, scale, originY, clipId, isFixed,
                      isStudioPreview);
}

void ParticleWorld::PopulateBlockBatch(const EmitterLayerDef& layer, const std::uint16_t blockIdx,
                                       const std::uint32_t batch, const float originX, const float originY,
                                       const float baseRot, const float effScale, const float radiusOverride,
                                       const float effSpeedScale) noexcept {
  BlockHeader& hdr = headers_[blockIdx];
  ParticleBlock2D& blk = blocks2D_[blockIdx];
  ParticleBlockHeight* hBlk = (hdr.heightBlockIdx != kInvalidBlock) ? &blocksHeight_[hdr.heightBlockIdx] : nullptr;

  for (std::uint32_t n = 0U; n < batch; ++n) {
    const std::uint16_t p = hdr.count++;
    const SpawnPointAndDir sp = SampleEmitShape(*this, layer, originX, originY, baseRot, effScale, radiusOverride);
    const float spd = NextRange(layer.speed.min, layer.speed.max) * effScale * effSpeedScale;
    const float life = std::max(kMinLifetimeSec, NextRange(layer.lifetime.min, layer.lifetime.max));
    blk.x[p] = sp.x;
    blk.y[p] = sp.y;
    blk.vx[p] = std::cos(sp.dirRad) * spd;
    blk.vy[p] = std::sin(sp.dirRad) * spd;
    blk.t[p] = 0.0F;
    blk.invLife[p] = 1.0F / life;
    blk.rot[p] = layer.alignToVelocity ? sp.dirRad : (NextRange(layer.initialRot.min, layer.initialRot.max) + baseRot);
    blk.angVel[p] = NextRange(layer.angVel.min, layer.angVel.max);

    const std::uint32_t metaRnd = NextRandomU32();
    const auto seed16 = static_cast<std::uint16_t>(metaRnd & 0xFFFFU);
    const auto sizeJit = static_cast<std::uint8_t>((metaRnd >> 16U) & 0xFFU);
    const std::uint16_t safeFrameCount =
        std::min<std::uint16_t>(layer.uvFrameCount, static_cast<std::uint16_t>(kMaxFlipbookFrames));
    const std::uint8_t fbStart = (layer.flipbookRandomStart && safeFrameCount > 1U)
                                     ? static_cast<std::uint8_t>((metaRnd >> 24U) % safeFrameCount)
                                     : 0U;
    blk.packedMeta[p] = PackParticleMeta(seed16, sizeJit, fbStart);

    if (hBlk != nullptr) {
      hBlk->z[p] = std::max(0.0F, NextRange(layer.initialZ.min, layer.initialZ.max) * effScale);
      hBlk->vz[p] = NextRange(layer.initialVz.min, layer.initialVz.max) * effScale * effSpeedScale;
    }
  }
}

std::uint32_t ParticleWorld::ComputeEmitAllowance(const EmitterLayerDef& layer, const std::uint16_t layerIdx,
                                                  const std::uint16_t emitterSlot,
                                                  const std::uint32_t requested) const noexcept {
  if (!layer.IsActive() || layer.qualityMinTier > qualityTier_ || (reducedFlash_ && layer.reducedFlash.disableLayer) ||
      activeParticleCount_ >= maxActiveCap_) {
    return 0U;
  }
  std::uint32_t allowed = std::min(requested, maxActiveCap_ - activeParticleCount_);
  if (emitterSlot != kInvalidEmitter && layer.maxParticles > 0U) {
    const std::uint32_t curActive = emitters_[emitterSlot].layerActiveCounts[layerIdx];
    allowed = (curActive >= layer.maxParticles) ? 0U : std::min(allowed, layer.maxParticles - curActive);
  }
  return allowed;
}

std::uint32_t ParticleWorld::EmitLayerParticles(const EffectId effectId, const ParticleEffectDef& effect,
                                                const std::uint16_t layerIdx, const std::uint16_t emitterSlot,
                                                const float originX, const float originY, const float baseRot,
                                                const float scale, const float radiusOverride, const SDL_FColor tint,
                                                const std::int32_t layerOverride, const std::uint8_t clipId,
                                                const std::int8_t fixedOverride, const bool isStudioPreview,
                                                std::uint32_t count, const float speedScale) noexcept {
  if (count == 0U || layerIdx >= effect.layerCount || activeParticleCount_ >= maxActiveCap_) {
    return 0U;
  }
  const EmitterLayerDef& layer = effect.layers[layerIdx];
  std::uint32_t remaining = ComputeEmitAllowance(layer, layerIdx, emitterSlot, count);
  if (remaining == 0U) {
    return 0U;
  }

  const std::int32_t renderLayer = (layerOverride >= 0) ? layerOverride : layer.layer;
  const bool isFixed = (fixedOverride >= 0) ? (fixedOverride != 0) : layer.isFixed;
  const float effScale = std::max(0.01F, scale);
  const float effSpeedScale = std::isfinite(speedScale) ? std::max(0.0F, speedScale) : 1.0F;
  std::uint32_t spawned = 0U;

  while (remaining > 0U) {
    const std::uint16_t blockIdx = FindOrAcquireBlock(effectId, effect, layerIdx, emitterSlot, renderLayer, tint,
                                                      effScale, originY, clipId, isFixed, isStudioPreview);
    if (blockIdx == kInvalidBlock) {
      break;
    }
    const std::uint32_t batch = std::min(remaining, kBlockSize - headers_[blockIdx].count);
    PopulateBlockBatch(layer, blockIdx, batch, originX, originY, baseRot, effScale, radiusOverride, effSpeedScale);
    spawned += batch;
    remaining -= batch;
    activeParticleCount_ += batch;
    if (emitterSlot != kInvalidEmitter) {
      emitters_[emitterSlot].activeParticles += batch;
      emitters_[emitterSlot].layerActiveCounts[layerIdx] += batch;
    }
  }
  return spawned;
}

void ParticleWorld::QueueDelayedBurst(const DelayedBurst& entry) noexcept {
  if (delayedBurstCount_ < kMaxDelayedBursts) {
    delayedBursts_[delayedBurstCount_++] = entry;
  } else {
    droppedBursts_.fetch_add(1U, std::memory_order_relaxed);
  }
}

std::uint32_t ParticleWorld::FireDelayedOneShot(const DelayedBurst& entry) noexcept {
  const ParticleEffectDef* effect = effects_.GetEffect(entry.effectId);
  if (effect == nullptr || entry.layerIdx >= effect->layerCount) {
    return 0U;
  }
  const EmitterLayerDef& layer = effect->layers[entry.layerIdx];
  if (!layer.IsActive()) {
    return 0U;
  }
  const std::uint32_t baseCount = (entry.params.explicitCount > 0U) ? entry.params.explicitCount : layer.burstCount;
  if (baseCount == 0U) {
    return 0U;
  }
  const float rfScale = reducedFlash_ ? layer.reducedFlash.countScale : 1.0F;
  const std::uint32_t finalCount = ComputeScaledCount(baseCount, entry.params.countScale * budgetScale_ * rfScale);
  return EmitLayerParticles(entry.effectId, *effect, entry.layerIdx, kInvalidEmitter, entry.params.x, entry.params.y,
                            entry.params.angleRad, entry.params.scale, entry.params.radiusOverride, entry.params.tint,
                            entry.params.layerOverride, entry.params.clipId, entry.params.fixedOverride, false,
                            finalCount, entry.params.speedScale);
}

std::uint32_t ParticleWorld::FireDelayedEmitterBurst(const DelayedBurst& entry, EmitterSlot& em,
                                                     const std::uint16_t slotIdx) noexcept {
  const ParticleEffectDef* effect = effects_.GetEffect(em.effectId);
  if (effect == nullptr || entry.layerIdx >= effect->layerCount) {
    return 0U;
  }
  const EmitterLayerDef& layer = effect->layers[entry.layerIdx];
  if (!layer.IsActive() || layer.burstCount == 0U) {
    return 0U;
  }
  const float rfScale = reducedFlash_ ? layer.reducedFlash.countScale : 1.0F;
  const float factor = entry.params.countScale * em.intensity * budgetScale_ * rfScale;
  const std::uint32_t finalCount = ComputeScaledCount(layer.burstCount, factor);
  return EmitLayerParticles(em.effectId, *effect, entry.layerIdx, slotIdx, em.x + em.offsetX, em.y + em.offsetY,
                            em.rotation, em.scale, em.radiusOverride, em.tint, em.layerOverride, em.clipId,
                            em.fixedOverride, em.studioPreview, finalCount, 1.0F);
}

float ParticleWorld::ResolveDelayedBurstDt(const EmitterClock clock, const bool isStudioPreview, const float simDt,
                                           const float unscaledDt) const noexcept {
  if (isStudioPreview && studioPreviewClockActive_) {
    return (std::isfinite(studioPreviewDt_) && studioPreviewDt_ > 0.0F) ? std::min(studioPreviewDt_, 2.0F) : 0.0F;
  }
  return (clock == EmitterClock::Unscaled) ? unscaledDt : simDt;
}

bool ParticleWorld::TickSingleDelayedBurst(DelayedBurst& entry, const float simDt, const float unscaledDt,
                                           std::uint32_t& spawned) noexcept {
  EmitterSlot* em = nullptr;
  if (entry.emitterHandle.IsValid()) {
    em = ResolveEmitter(entry.emitterHandle);
    if (em == nullptr || em->stopped) {
      return false;
    }
    if (em->paused) {
      return true;
    }
  }

  const float dt = ResolveDelayedBurstDt(entry.clock, entry.isStudioPreview, simDt, unscaledDt);
  if (dt <= 0.0F) {
    return true;
  }

  entry.delayRemaining -= dt;
  if (entry.delayRemaining > 0.0F) {
    return true;
  }

  if (em != nullptr) {
    spawned += FireDelayedEmitterBurst(entry, *em, static_cast<std::uint16_t>(entry.emitterHandle.SlotIndex()));
  } else {
    spawned += FireDelayedOneShot(entry);
  }
  return false;
}

std::uint32_t ParticleWorld::StepDelayedBursts(const float simDt, const float unscaledDt) noexcept {
  std::uint32_t spawned = 0U;
  std::uint32_t writeIdx = 0U;
  const std::uint32_t count = delayedBurstCount_;
  for (std::uint32_t i = 0U; i < count; ++i) {
    DelayedBurst& entry = delayedBursts_[i];
    if (TickSingleDelayedBurst(entry, simDt, unscaledDt, spawned)) {
      if (writeIdx != i) {
        delayedBursts_[writeIdx] = entry;
      }
      ++writeIdx;
    }
  }
  delayedBurstCount_ = writeIdx;
  return spawned;
}

std::uint32_t ParticleWorld::Burst(const EffectId id, const BurstParams& params) noexcept {
  const ParticleEffectDef* effect = effects_.GetEffect(id);
  if (effect == nullptr || effect->layerCount == 0U) {
    return 0U;
  }
  std::uint32_t total = 0U;
  for (std::uint32_t l = 0U; l < effect->layerCount; ++l) {
    const EmitterLayerDef& layer = effect->layers[l];
    const std::uint32_t baseCount = (params.explicitCount > 0U) ? params.explicitCount : layer.burstCount;
    if (!layer.IsActive() || baseCount == 0U) {
      continue;
    }
    if (std::isfinite(layer.startDelay) && layer.startDelay > 0.0F) {
      DelayedBurst delayed{};
      delayed.params = params;
      delayed.effectId = id;
      delayed.delayRemaining = layer.startDelay;
      delayed.layerIdx = static_cast<std::uint16_t>(l);
      delayed.clock = effect->clock;
      QueueDelayedBurst(delayed);
      continue;
    }
    const float rfScale = reducedFlash_ ? layer.reducedFlash.countScale : 1.0F;
    const float factor = params.countScale * budgetScale_ * rfScale;
    const std::uint32_t finalCount = ComputeScaledCount(baseCount, factor);
    total += EmitLayerParticles(id, *effect, static_cast<std::uint16_t>(l), kInvalidEmitter, params.x, params.y,
                                params.angleRad, params.scale, params.radiusOverride, params.tint, params.layerOverride,
                                params.clipId, params.fixedOverride, false, finalCount, params.speedScale);
  }
  return total;
}

ParticleHandle ParticleWorld::Spawn(const EffectId id, const SpawnParams& params) noexcept {
  const ParticleEffectDef* effect = effects_.GetEffect(id);
  if (effect == nullptr || freeEmitterSlots_.empty()) {
    return ParticleHandle{};
  }
  const std::uint16_t slotIdx = freeEmitterSlots_.back();
  freeEmitterSlots_.pop_back();

  EmitterSlot& em = emitters_[slotIdx];
  const std::uint32_t gen = (em.generation == 0U) ? 1U : em.generation;
  em = EmitterSlot{};
  em.generation = gen;
  em.layerHeadBlocks.fill(kInvalidBlock);
  em.effectId = id;
  em.ownerEntityId = params.ownerEntityId;
  em.tint = params.tint;
  em.x = params.x;
  em.y = params.y;
  em.offsetX = params.offsetX;
  em.offsetY = params.offsetY;
  em.rotation = params.rotation;
  em.scale = std::max(0.01F, params.scale);
  em.rateScale = std::max(0.0F, params.rateScale);
  em.intensity = std::max(0.0F, params.intensity);
  em.duration = params.durationOverride;
  em.radiusOverride = params.radiusOverride;
  em.layerOverride = params.layerOverride;
  em.clipId = params.clipId;
  em.fixedOverride = params.fixedOverride;
  em.inUse = true;
  em.paused = params.paused;
  em.stopped = false;
  em.studioPreview = params.studioPreview;
  em.activeListIdx = static_cast<std::uint16_t>(activeEmitterSlots_.size());
  activeEmitterSlots_.push_back(slotIdx);
  ++activeEmitterCount_;

  const ParticleHandle handle = ParticleHandle::Make(slotIdx, em.generation);
  if (params.autoBurst && !params.paused) {
    static_cast<void>(BurstFromHandle(handle, 1.0F));
  }
  return handle;
}

void ParticleWorld::ConfigureAttachedEmitter(const ParticleHandle handle, const bool stopOnDestroy) noexcept {
  if (EmitterSlot* em = ResolveEmitter(handle)) {
    em->attachedViaComponent = true;
    em->stopOnDestroy = stopOnDestroy;
  }
}

ParticleHandle ParticleWorld::UpdateExistingAttachment(const Entity entity, ParticleEmitterAttachment& existing,
                                                       const EffectId id, const float wx, const float wy,
                                                       const float offsetX, const float offsetY) noexcept {
  if (existing.handle.IsValid() && IsAlive(existing.handle) && existing.effectId != id) {
    Stop(existing.handle);
    existing.handle = ParticleHandle{};
  }
  existing.effectId = id;
  existing.offsetX = offsetX;
  existing.offsetY = offsetY;
  if (!existing.handle.IsValid() && existing.AutoPlay() && existing.Enabled() && id.IsValid()) {
    SpawnParams sp{};
    sp.ownerEntityId = entity.id;
    sp.x = wx;
    sp.y = wy;
    sp.offsetX = offsetX;
    sp.offsetY = offsetY;
    existing.handle = Spawn(id, sp);
  } else if (existing.handle.IsValid()) {
    SetOffset(existing.handle, offsetX, offsetY);
    SetPos(existing.handle, wx, wy);
  }
  ConfigureAttachedEmitter(existing.handle, existing.StopOnDestroy());
  return existing.handle;
}

ParticleHandle ParticleWorld::Attach(Registry& registry, const Entity entity, const EffectId id, const float offsetX,
                                     const float offsetY) {
  if (!registry.IsAlive(entity)) {
    return ParticleHandle{};
  }
  float wx = 0.0F;
  float wy = 0.0F;
  if (const auto* gt = registry.TryGetComponentPtr<GlobalTransformComponent>(entity)) {
    wx = gt->position.x + gt->pivot.x;
    wy = gt->position.y + gt->pivot.y;
  } else if (const auto* pos = registry.TryGetComponentPtr<PositionComponent>(entity)) {
    wx = pos->value.x;
    wy = pos->value.y;
  }

  if (auto* existing = registry.TryGetComponentPtr<ParticleEmitterAttachment>(entity)) {
    return UpdateExistingAttachment(entity, *existing, id, wx, wy, offsetX, offsetY);
  }

  ParticleEmitterAttachment att{};
  att.effectId = id;
  att.offsetX = offsetX;
  att.offsetY = offsetY;
  if (id.IsValid()) {
    SpawnParams sp{};
    sp.ownerEntityId = entity.id;
    sp.x = wx;
    sp.y = wy;
    sp.offsetX = offsetX;
    sp.offsetY = offsetY;
    att.handle = Spawn(id, sp);
    ConfigureAttachedEmitter(att.handle, att.StopOnDestroy());
  }
  registry.AddComponent(entity, att);
  return att.handle;
}

std::uint32_t ParticleWorld::BurstFromHandle(const ParticleHandle handle, const float countScale) noexcept {
  EmitterSlot* em = ResolveEmitter(handle);
  if (em == nullptr) {
    return 0U;
  }
  const ParticleEffectDef* effect = effects_.GetEffect(em->effectId);
  if (effect == nullptr) {
    return 0U;
  }
  const auto slotIdx = static_cast<std::uint16_t>(handle.SlotIndex());
  std::uint32_t total = 0U;
  for (std::uint32_t l = 0U; l < effect->layerCount; ++l) {
    const EmitterLayerDef& layer = effect->layers[l];
    if (!layer.IsActive() || layer.burstCount == 0U) {
      continue;
    }
    if (std::isfinite(layer.startDelay) && layer.startDelay > 0.0F) {
      DelayedBurst delayed{};
      delayed.emitterHandle = handle;
      delayed.params.countScale = countScale;
      delayed.effectId = em->effectId;
      delayed.delayRemaining = layer.startDelay;
      delayed.layerIdx = static_cast<std::uint16_t>(l);
      delayed.clock = effect->clock;
      delayed.isStudioPreview = em->studioPreview;
      QueueDelayedBurst(delayed);
      continue;
    }
    const float rfScale = reducedFlash_ ? layer.reducedFlash.countScale : 1.0F;
    const float factor = countScale * em->intensity * budgetScale_ * rfScale;
    const std::uint32_t finalCount = ComputeScaledCount(layer.burstCount, factor);
    total += EmitLayerParticles(em->effectId, *effect, static_cast<std::uint16_t>(l), slotIdx, em->x + em->offsetX,
                                em->y + em->offsetY, em->rotation, em->scale, em->radiusOverride, em->tint,
                                em->layerOverride, em->clipId, em->fixedOverride, em->studioPreview, finalCount, 1.0F);
  }
  return total;
}

ParticleWorld::EmitterSlot* ParticleWorld::ResolveEmitter(const ParticleHandle handle) noexcept {
  if (!handle.IsValid()) {
    return nullptr;
  }
  const std::uint32_t slotIdx = handle.SlotIndex();
  if (slotIdx >= emitters_.size()) {
    return nullptr;
  }
  EmitterSlot& em = emitters_[slotIdx];
  if (!em.inUse || em.generation != handle.Generation()) {
    return nullptr;
  }
  return &em;
}

const ParticleWorld::EmitterSlot* ParticleWorld::ResolveEmitter(const ParticleHandle handle) const noexcept {
  if (!handle.IsValid()) {
    return nullptr;
  }
  const std::uint32_t slotIdx = handle.SlotIndex();
  if (slotIdx >= emitters_.size()) {
    return nullptr;
  }
  const EmitterSlot& em = emitters_[slotIdx];
  if (!em.inUse || em.generation != handle.Generation()) {
    return nullptr;
  }
  return &em;
}

bool ParticleWorld::IsAlive(const ParticleHandle handle) const noexcept { return ResolveEmitter(handle) != nullptr; }

void ParticleWorld::SetPos(const ParticleHandle handle, const float x, const float y) noexcept {
  if (EmitterSlot* em = ResolveEmitter(handle)) {
    em->x = x;
    em->y = y;
  }
}

void ParticleWorld::SetOffset(const ParticleHandle handle, const float offsetX, const float offsetY) noexcept {
  if (EmitterSlot* em = ResolveEmitter(handle)) {
    em->offsetX = offsetX;
    em->offsetY = offsetY;
  }
}

void ParticleWorld::SetTint(const ParticleHandle handle, const SDL_FColor tint) noexcept {
  if (EmitterSlot* em = ResolveEmitter(handle)) {
    em->tint = tint;
    for (const std::uint16_t head : em->layerHeadBlocks) {
      std::uint16_t cur = head;
      while (cur != kInvalidBlock) {
        headers_[cur].tint = tint;
        cur = headers_[cur].nextBlockIdx;
      }
    }
  }
}

void ParticleWorld::SetIntensity(const ParticleHandle handle, const float intensity) noexcept {
  if (EmitterSlot* em = ResolveEmitter(handle); em != nullptr && std::isfinite(intensity)) {
    em->intensity = std::max(0.0F, intensity);
  }
}

void ParticleWorld::SetScale(const ParticleHandle handle, const float scale) noexcept {
  if (EmitterSlot* em = ResolveEmitter(handle); em != nullptr && std::isfinite(scale)) {
    em->scale = std::max(0.01F, scale);
  }
}

void ParticleWorld::SetRateScale(const ParticleHandle handle, const float rateScale) noexcept {
  if (EmitterSlot* em = ResolveEmitter(handle); em != nullptr && std::isfinite(rateScale)) {
    em->rateScale = std::max(0.0F, rateScale);
  }
}

void ParticleWorld::SetRotation(const ParticleHandle handle, const float rotationRad) noexcept {
  if (EmitterSlot* em = ResolveEmitter(handle); em != nullptr && std::isfinite(rotationRad)) {
    em->rotation = rotationRad;
  }
}

void ParticleWorld::SetAttractor(const ParticleHandle handle, const AttractorHandle attractor) noexcept {
  if (EmitterSlot* em = ResolveEmitter(handle)) {
    em->boundAttractor = attractor;
  }
}

void ParticleWorld::SetAttractorEntity(const ParticleHandle handle, const std::uint64_t entityId) noexcept {
  if (EmitterSlot* em = ResolveEmitter(handle)) {
    em->attractorEntityId = entityId;
  }
}

void ParticleWorld::Pause(const ParticleHandle handle) noexcept {
  if (EmitterSlot* em = ResolveEmitter(handle)) {
    em->paused = true;
  }
}

void ParticleWorld::Resume(const ParticleHandle handle) noexcept {
  if (EmitterSlot* em = ResolveEmitter(handle)) {
    em->paused = false;
  }
}

void ParticleWorld::Stop(const ParticleHandle handle) noexcept {
  if (EmitterSlot* em = ResolveEmitter(handle)) {
    em->stopped = true;
    if (em->activeParticles == 0U) {
      ReclaimEmitterSlot(static_cast<std::uint16_t>(handle.SlotIndex()));
    }
  }
}

void ParticleWorld::Kill(const ParticleHandle handle) noexcept {
  EmitterSlot* em = ResolveEmitter(handle);
  if (em == nullptr) {
    return;
  }
  const auto slotIdx = static_cast<std::uint16_t>(handle.SlotIndex());
  for (std::uint32_t l = 0U; l < kMaxLayersPerEffect; ++l) {
    std::uint16_t cur = em->layerHeadBlocks[l];
    em->layerHeadBlocks[l] = kInvalidBlock;
    em->layerActiveCounts[l] = 0U;
    while (cur != kInvalidBlock) {
      const std::uint16_t next = headers_[cur].nextBlockIdx;
      const std::uint16_t count = headers_[cur].count;
      activeParticleCount_ = (activeParticleCount_ >= count) ? (activeParticleCount_ - count) : 0U;
      headers_[cur].emitterSlot = kInvalidEmitter;
      headers_[cur].nextBlockIdx = kInvalidBlock;
      headers_[cur].count = 0U;
      ReleaseBlock(cur);
      cur = next;
    }
  }
  em->activeParticles = 0U;
  ReclaimEmitterSlot(slotIdx);
}

void ParticleWorld::UnlinkBlockFromEmitter(const std::uint16_t blockIdx) noexcept {
  static_assert(kInvalidEmitter >= kMaxEmitters);
  const BlockHeader& hdr = headers_[blockIdx];
  if (hdr.emitterSlot >= kMaxEmitters) {
    return;
  }
  EmitterSlot& em = emitters_[hdr.emitterSlot];
  std::uint16_t* link = &em.layerHeadBlocks[hdr.layerIdx];
  while (*link != kInvalidBlock) {
    if (*link == blockIdx) {
      *link = headers_[blockIdx].nextBlockIdx;
      return;
    }
    link = &headers_[*link].nextBlockIdx;
  }
}

void ParticleWorld::ReleaseBlock(const std::uint16_t blockIdx) noexcept {
  if (blockIdx >= blocks2D_.size() || !headers_[blockIdx].inUse) {
    return;
  }
  UnlinkBlockFromEmitter(blockIdx);
  BlockHeader& hdr = headers_[blockIdx];
  const std::uint16_t listIdx = hdr.activeListIdx;
  if (hdr.heightBlockIdx != kInvalidBlock) {
    freeHeightBlocks_.push_back(hdr.heightBlockIdx);
  }
  hdr = BlockHeader{};
  freeBlocks_.push_back(blockIdx);

  if (listIdx < activeBlocks_.size() && activeBlocks_[listIdx] == blockIdx) {
    const std::uint16_t backIdx = activeBlocks_.back();
    activeBlocks_[listIdx] = backIdx;
    activeBlocks_.pop_back();
    if (listIdx < activeBlocks_.size()) {
      headers_[backIdx].activeListIdx = listIdx;
    }
  }
}

void ParticleWorld::ApplyBlockRemovedCount(const std::uint16_t blockIdx, const std::uint16_t removed) noexcept {
  if (removed == 0U) {
    return;
  }
  activeParticleCount_ = (activeParticleCount_ >= removed) ? (activeParticleCount_ - removed) : 0U;
  const BlockHeader& hdr = headers_[blockIdx];
  static_assert(kInvalidEmitter >= kMaxEmitters);
  if (hdr.emitterSlot < kMaxEmitters) {
    EmitterSlot& em = emitters_[hdr.emitterSlot];
    em.activeParticles = (em.activeParticles >= removed) ? (em.activeParticles - removed) : 0U;
    std::uint32_t& layerCnt = em.layerActiveCounts[hdr.layerIdx];
    layerCnt = (layerCnt >= removed) ? (layerCnt - removed) : 0U;
  }
}

void ParticleWorld::ReclaimEmitterSlot(const std::uint16_t slotIdx) noexcept {
  if (slotIdx >= kMaxEmitters) {
    return;
  }
  EmitterSlot& em = emitters_[slotIdx];
  if (!em.inUse) {
    return;
  }
  const std::uint16_t listIdx = em.activeListIdx;
  if (listIdx < activeEmitterSlots_.size() && activeEmitterSlots_[listIdx] == slotIdx) {
    const std::uint16_t backSlot = activeEmitterSlots_.back();
    activeEmitterSlots_[listIdx] = backSlot;
    activeEmitterSlots_.pop_back();
    if (listIdx < activeEmitterSlots_.size()) {
      emitters_[backSlot].activeListIdx = listIdx;
    }
  }
  const std::uint32_t nextGen = (em.generation + 1U == 0U) ? 1U : (em.generation + 1U);
  em = EmitterSlot{};
  em.generation = nextGen;
  em.layerHeadBlocks.fill(kInvalidBlock);
  freeEmitterSlots_.push_back(slotIdx);
  activeEmitterCount_ = (activeEmitterCount_ > 0U) ? (activeEmitterCount_ - 1U) : 0U;
}

AttractorHandle ParticleWorld::AddAttractor(const AttractorDesc& desc) noexcept {
  if (freeAttractorSlots_.empty()) {
    return AttractorHandle{};
  }
  const std::uint16_t slotIdx = freeAttractorSlots_.back();
  freeAttractorSlots_.pop_back();

  AttractorSlot& slot = attractors_[slotIdx];
  const std::uint32_t gen = (slot.generation == 0U) ? 1U : slot.generation;
  slot.x = desc.x;
  slot.y = desc.y;
  slot.strength = desc.strength;
  slot.radius = desc.radius;
  slot.invRadius = (desc.radius > 0.0F) ? (1.0F / desc.radius) : 0.0F;
  slot.tangentStrength = desc.tangentStrength;
  const float kr = std::max(0.0F, desc.killRadius);
  slot.killRadiusSq = kr * kr;
  slot.channelMask = desc.channelMask;
  slot.generation = gen;
  slot.inUse = true;
  slot.enabled = desc.enabled;
  return AttractorHandle::Make(slotIdx, gen);
}

bool ParticleWorld::UpdateAttractor(const AttractorHandle handle, const AttractorDesc& desc) noexcept {
  if (!IsAttractorAlive(handle)) {
    return false;
  }
  AttractorSlot& slot = attractors_[handle.SlotIndex()];
  slot.x = desc.x;
  slot.y = desc.y;
  slot.strength = desc.strength;
  slot.radius = desc.radius;
  slot.invRadius = (desc.radius > 0.0F) ? (1.0F / desc.radius) : 0.0F;
  slot.tangentStrength = desc.tangentStrength;
  const float kr = std::max(0.0F, desc.killRadius);
  slot.killRadiusSq = kr * kr;
  slot.channelMask = desc.channelMask;
  slot.enabled = desc.enabled;
  return true;
}

bool ParticleWorld::RemoveAttractor(const AttractorHandle handle) noexcept {
  if (!IsAttractorAlive(handle)) {
    return false;
  }
  const auto slotIdx = static_cast<std::uint16_t>(handle.SlotIndex());
  AttractorSlot& slot = attractors_[slotIdx];
  const std::uint32_t nextGen = (slot.generation + 1U == 0U) ? 1U : (slot.generation + 1U);
  slot = AttractorSlot{};
  slot.generation = nextGen;
  freeAttractorSlots_.push_back(slotIdx);
  return true;
}

bool ParticleWorld::IsAttractorAlive(const AttractorHandle handle) const noexcept {
  if (!handle.IsValid()) {
    return false;
  }
  const std::uint32_t slotIdx = handle.SlotIndex();
  if (slotIdx >= attractors_.size()) {
    return false;
  }
  const AttractorSlot& slot = attractors_[slotIdx];
  return slot.inUse && slot.generation == handle.Generation();
}

void ParticleWorld::SetAttachmentQuery(std::unique_ptr<AttachmentQueryHolder> holder) noexcept {
  attachmentQuery_ = std::move(holder);
}

namespace {

void ResolveEntityWorldPos(const Registry& registry, const Entity entity, float& outX, float& outY) noexcept {
  if (const auto* gt = registry.TryGetComponentPtr<GlobalTransformComponent>(entity)) {
    outX = gt->position.x + gt->pivot.x;
    outY = gt->position.y + gt->pivot.y;
  } else if (const auto* pos = registry.TryGetComponentPtr<PositionComponent>(entity)) {
    outX = pos->value.x;
    outY = pos->value.y;
  }
}

}  // namespace

void ParticleWorld::SyncSingleAttachment(const Registry& registry, const Entity entity,
                                         ParticleEmitterAttachment& att) noexcept {
  float wx = 0.0F;
  float wy = 0.0F;
  ResolveEntityWorldPos(registry, entity, wx, wy);

  if (EmitterSlot* existing = ResolveEmitter(att.handle)) {
    if (existing->effectId != att.effectId) {
      Stop(att.handle);
      att.handle = ParticleHandle{};
    }
  } else if (att.handle.IsValid()) {
    att.handle = ParticleHandle{};
  }

  if (!att.Enabled()) {
    if (EmitterSlot* em = ResolveEmitter(att.handle)) {
      em->paused = true;
      em->pausedByAttachment = true;
      em->stopOnDestroy = att.StopOnDestroy();
    }
    return;
  }

  if (!att.handle.IsValid() && att.AutoPlay() && att.effectId.IsValid()) {
    SpawnParams sp{};
    sp.ownerEntityId = entity.id;
    sp.x = wx;
    sp.y = wy;
    sp.offsetX = att.offsetX;
    sp.offsetY = att.offsetY;
    att.handle = Spawn(att.effectId, sp);
    if (EmitterSlot* em = ResolveEmitter(att.handle)) {
      em->attachedViaComponent = true;
      em->stopOnDestroy = att.StopOnDestroy();
    }
    return;
  }

  if (EmitterSlot* em = ResolveEmitter(att.handle)) {
    em->attachedViaComponent = true;
    em->stopOnDestroy = att.StopOnDestroy();
    if (em->pausedByAttachment) {
      em->paused = false;
      em->pausedByAttachment = false;
    }
    em->x = wx;
    em->y = wy;
    em->offsetX = att.offsetX;
    em->offsetY = att.offsetY;
  }
}

bool ParticleWorld::CheckEmitterOwnerAlive(const Registry& registry, const std::uint16_t slotIdx,
                                           const EmitterSlot& em) noexcept {
  if (em.ownerEntityId == kInvalidEntityID) {
    return true;
  }
  const Entity owner{em.ownerEntityId};
  const ParticleHandle handle = ParticleHandle::Make(slotIdx, em.generation);
  if (!registry.IsAlive(owner)) {
    if (em.stopOnDestroy) {
      Kill(handle);
    } else {
      Stop(handle);
    }
    return false;
  }
  if (em.attachedViaComponent && registry.TryGetComponentPtr<ParticleEmitterAttachment>(owner) == nullptr) {
    Stop(handle);
    return false;
  }
  return true;
}

void ParticleWorld::SyncEmitterOwnersAndAttractors(const Registry& registry) noexcept {
  for (std::size_t idx = activeEmitterSlots_.size(); idx > 0U;) {
    --idx;
    if (idx >= activeEmitterSlots_.size()) {
      continue;
    }
    const std::uint16_t slotIdx = activeEmitterSlots_[idx];
    const EmitterSlot& em = emitters_[slotIdx];
    if (!em.inUse || !CheckEmitterOwnerAlive(registry, slotIdx, em)) {
      continue;
    }
    if (em.attractorEntityId == kInvalidEntityID || !IsAttractorAlive(em.boundAttractor)) {
      continue;
    }
    const Entity target{em.attractorEntityId};
    if (registry.IsAlive(target)) {
      AttractorSlot& attr = attractors_[em.boundAttractor.SlotIndex()];
      ResolveEntityWorldPos(registry, target, attr.x, attr.y);
    }
  }
}

void ParticleWorld::SyncAttachments(Registry& registry) {
  if (registry.TryComponent<ParticleEmitterAttachment>().has_value()) {
    if (!attachmentQuery_ || attachmentQuery_->boundRegistry != &registry) {
      auto holder = std::make_unique<AttachmentQueryHolder>();
      holder->boundRegistry = &registry;
      holder->query = registry.CreateQuery<ParticleEmitterAttachment>();
      attachmentQuery_ = std::move(holder);
    }
    attachmentQuery_->query->Update();
    attachmentQuery_->query->ForEach([this, &registry](const Entity entity, ParticleEmitterAttachment& att) {
      SyncSingleAttachment(registry, entity, att);
    });
  }
  SyncEmitterOwnersAndAttractors(registry);
}

ParticleWorld& ParticleWorld::Ensure(Registry& registry, const std::uint32_t maxBlocks) {
  if (auto* existing = registry.TryGet<ParticleWorld>()) {
    return *existing;
  }
  return registry.Set<ParticleWorld>(ParticleWorld(maxBlocks));
}

std::size_t ParticleWorld::GetEstimatedMemoryBytes() const noexcept {
  std::size_t total = 0U;
  total += blocks2D_.capacity() * sizeof(ParticleBlock2D);
  total += blocksHeight_.capacity() * sizeof(ParticleBlockHeight);
  total += vertexScratch_.capacity() * sizeof(SDL_Vertex);
  total += headers_.capacity() * sizeof(BlockHeader);
  total += blockRemovedCounts_.capacity() * sizeof(std::uint16_t);
  total += freeBlocks_.storage.capacity() * sizeof(std::uint16_t);
  total += freeHeightBlocks_.storage.capacity() * sizeof(std::uint16_t);
  total += activeBlocks_.storage.capacity() * sizeof(std::uint16_t);
  total += renderBlockRefs_.capacity() * sizeof(RenderBlockRef);
  total += emitters_.capacity() * sizeof(EmitterSlot);
  total += freeEmitterSlots_.storage.capacity() * sizeof(std::uint16_t);
  total += activeEmitterSlots_.storage.capacity() * sizeof(std::uint16_t);
  total += attractors_.capacity() * sizeof(AttractorSlot);
  total += freeAttractorSlots_.storage.capacity() * sizeof(std::uint16_t);
  total += pendingBursts_.capacity() * sizeof(QueuedBurst);
  total += delayedBursts_.capacity() * sizeof(DelayedBurst);
  total += textureSlots_.capacity() * sizeof(TextureSlot);
  return total;
}

}  // namespace octarine::particles
