#pragma once

#include <SDL3/SDL.h>

#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ECS/Entity.h"
#include "Renderer/RenderCommands.h"
#include "Systems/Particles/ParticleEffectDef.h"
#include "Systems/Particles/ParticleTypes.h"

class AssetManager;
class MaterialRegistry;
class Registry;

namespace octarine::particles {

// Homogeneous 256-particle hot 2D SoA block (9 arrays x 256 x 4 B = 9,216 B = 36 B/particle).
struct alignas(64) ParticleBlock2D {
  float x[256]{};
  float y[256]{};
  float vx[256]{};
  float vy[256]{};
  float t[256]{};
  float invLife[256]{};
  float rot[256]{};
  float angVel[256]{};
  std::uint32_t packedMeta[256]{};
};
static_assert(sizeof(ParticleBlock2D) == 9216U);
static_assert(alignof(ParticleBlock2D) == 64U);

// Opt-in cold 2.5D height side-arena block (2 arrays x 256 x 4 B = 2,048 B = 8 B/particle).
struct alignas(64) ParticleBlockHeight {
  float z[256]{};
  float vz[256]{};
};
static_assert(sizeof(ParticleBlockHeight) == 2048U);
static_assert(alignof(ParticleBlockHeight) == 64U);

// Bit-packing helpers for ParticleBlock2D::packedMeta:
//   bits  0..15: 16-bit per-particle random seed (seed01 = seed16 / 65535.0f)
//   bits 16..23: 8-bit size range interpolation factor (0..255 -> [size.min, size.max])
//   bits 24..31: 8-bit flipbook start frame offset
[[nodiscard]] constexpr std::uint32_t PackParticleMeta(const std::uint16_t seed16, const std::uint8_t sizeJitter,
                                                       const std::uint8_t flipbookStart) noexcept {
  return static_cast<std::uint32_t>(seed16) | (static_cast<std::uint32_t>(sizeJitter) << 16U) |
         (static_cast<std::uint32_t>(flipbookStart) << 24U);
}

[[nodiscard]] constexpr float UnpackSeed01(const std::uint32_t meta) noexcept {
  constexpr float kInv65535 = 1.0F / 65535.0F;
  return static_cast<float>(meta & 0xFFFFU) * kInv65535;
}

[[nodiscard]] constexpr float UnpackSizeFrac(const std::uint32_t meta) noexcept {
  constexpr float kInv255 = 1.0F / 255.0F;
  return static_cast<float>((meta >> 16U) & 0xFFU) * kInv255;
}

[[nodiscard]] constexpr std::uint8_t UnpackFlipbookStart(const std::uint32_t meta) noexcept {
  return static_cast<std::uint8_t>((meta >> 24U) & 0xFFU);
}

// High-scale 2D/2.5D particle simulation & rendering world (v2).
// Owns the paged 256-particle SoA arena, opt-in 2.5D height side-arena, generational EmitterPool
// and AttractorPool, linear atomic EnqueueBurst staging buffer, bounded SDL_Vertex scratch arena,
// texture/material caches, and isolated xorshift32 PRNG.
class ParticleWorld {
 public:
  static constexpr std::uint32_t kBlockSize = 256U;
  static constexpr std::uint32_t kInitialBlockCount = 64U;         // 16,384 particles (~0.56 MiB initial)
  static constexpr std::uint32_t kBlockGrowthIncrement = 64U;      // Grow blocks2D_ on demand in 64-block steps
  static constexpr std::uint32_t kDefaultBlockCount = 256U;        // 65,536 particles
  static constexpr std::uint32_t kMaxBlockCount = 400U;            // 102,400 particles
  static constexpr std::uint32_t kDefaultHeightBlockCount = 128U;  // 32,768 2.5D height particles
  static constexpr std::uint32_t kMaxEmitters = 2048U;
  static constexpr std::uint32_t kMaxAttractors = 32U;
  static constexpr std::uint32_t kMaxPendingBursts = 4096U;
  static constexpr std::uint32_t kMaxDelayedBursts = 512U;
  static constexpr std::uint32_t kMaxTextureSlots = 256U;
  static constexpr std::uint16_t kInvalidBlock = 0xFFFFU;
  static constexpr std::uint16_t kInvalidEmitter = 0xFFFFU;

  static constexpr int kMaxBatchVerts = kMaxParticleBatchVerts;
  static constexpr int kMaxBatchQuads = kMaxBatchVerts / 4;
  static constexpr int kMaxBatchIndices = kMaxBatchQuads * 6;
  static constexpr std::uint32_t kVertexScratchQuadIncrement = 4096U;
  static constexpr std::uint32_t kDefaultMaxQuads = 65536U + 16384U;  // 81,920 quads (2.5D shadow headroom)
  static constexpr std::uint32_t kDefaultSeed = 0x9E3779B9U;

  struct BlockHeader {
    SDL_FColor tint{1.0F, 1.0F, 1.0F, 1.0F};
    EffectId effectId{};
    std::int32_t renderLayer = 0;
    float scale = 1.0F;
    float sortAnchorY = 0.0F;
    std::uint16_t layerIdx = 0U;
    std::uint16_t emitterSlot = kInvalidEmitter;
    std::uint16_t count = 0U;
    std::uint16_t nextBlockIdx = kInvalidBlock;
    std::uint16_t heightBlockIdx = kInvalidBlock;
    std::uint16_t activeListIdx = kInvalidBlock;
    std::uint8_t clipId = 0U;
    EmitterClock clock = EmitterClock::Sim;
    bool isFixed = false;
    bool inUse = false;
    bool isStudioPreview = false;
    std::uint8_t pad[3]{};
  };

  struct EmitterSlot {
    SDL_FColor tint{1.0F, 1.0F, 1.0F, 1.0F};
    std::array<float, kMaxLayersPerEffect> emitAccumulators{};
    std::array<std::uint32_t, kMaxLayersPerEffect> layerActiveCounts{};
    std::array<std::uint16_t, kMaxLayersPerEffect> layerHeadBlocks{};
    std::uint64_t ownerEntityId = kInvalidEntityID;
    std::uint64_t attractorEntityId = kInvalidEntityID;
    AttractorHandle boundAttractor{};
    EffectId effectId{};
    std::uint32_t generation = 1U;
    std::uint32_t activeParticles = 0U;
    float x = 0.0F;
    float y = 0.0F;
    float offsetX = 0.0F;
    float offsetY = 0.0F;
    float rotation = 0.0F;
    float elapsed = 0.0F;
    float duration = 0.0F;
    float scale = 1.0F;
    float rateScale = 1.0F;
    float intensity = 1.0F;
    float radiusOverride = -1.0F;
    std::int32_t layerOverride = -1;
    std::uint16_t activeListIdx = kInvalidEmitter;
    std::uint8_t clipId = 0U;
    std::int8_t fixedOverride = -1;
    bool inUse = false;
    bool paused = false;
    bool stopped = false;
    bool studioPreview = false;
    bool stopOnDestroy = false;
    bool attachedViaComponent = false;
    bool pausedByAttachment = false;
    std::uint8_t pad = 0U;
  };

  struct AttractorSlot {
    float x = 0.0F;
    float y = 0.0F;
    float strength = 0.0F;
    float radius = 200.0F;
    float invRadius = 1.0F / 200.0F;
    float tangentStrength = 0.0F;
    float killRadiusSq = 0.0F;
    std::uint32_t channelMask = 0xFFFFFFFFU;
    std::uint32_t generation = 1U;
    bool inUse = false;
    bool enabled = true;
    std::uint8_t pad[2]{};
  };

  struct TextureSlot {
    std::string assetId{};
    SDL_Texture* texture = nullptr;
    UvRect uvRect{};
    std::uint64_t generation = 0ULL;
  };

  struct QueuedBurst {
    EffectId effectId{};
    BurstParams params{};
  };

  struct DelayedBurst {
    ParticleHandle emitterHandle{};
    BurstParams params{};
    EffectId effectId{};
    float delayRemaining = 0.0F;
    std::uint16_t layerIdx = 0U;
    EmitterClock clock = EmitterClock::Sim;
    bool isStudioPreview = false;
  };

  struct RenderBlockRef {
    SDL_Texture* texture = nullptr;
    std::int64_t depthBand = 0LL;
    float sortDepth = 0.0F;
    std::int32_t renderLayer = 0;
    std::uint16_t blockIdx = 0U;
    std::uint8_t materialId = 0U;
    BlendMode effectiveBlend = BlendMode::Blend;
    std::uint8_t clipId = 0U;
    bool isShadowOnly = false;
    bool suppressInlineShadow = false;
    std::uint8_t pad = 0U;
  };

  explicit ParticleWorld(std::uint32_t maxBlocks = kDefaultBlockCount,
                         std::uint32_t maxHeightBlocks = kDefaultHeightBlockCount);
  ~ParticleWorld();

  ParticleWorld(const ParticleWorld&) = delete;
  ParticleWorld& operator=(const ParticleWorld&) = delete;
  ParticleWorld(ParticleWorld&& other) noexcept;
  ParticleWorld& operator=(ParticleWorld&& other) noexcept;

  // Effect registry access (hot LUTs + parallel cold authoring slots).
  [[nodiscard]] ParticleEffectRegistry& Effects() noexcept { return effects_; }
  [[nodiscard]] const ParticleEffectRegistry& Effects() const noexcept { return effects_; }

  // Isolated deterministic xorshift32 PRNG (never touches gameplay SimRandom).
  void SetSeed(std::uint32_t seed) noexcept;
  [[nodiscard]] std::uint32_t RngState() const noexcept { return rngState_; }
  [[nodiscard]] std::uint32_t NextRandomU32() noexcept;
  [[nodiscard]] float NextFloat01() noexcept;
  [[nodiscard]] float NextRange(float lo, float hi) noexcept;

  // Clears all live particles, active blocks, emitters, and pending bursts while preserving
  // ParticleEffectRegistry, cached texture/material tables, and global policies.
  void ClearActive() noexcept;
  void ClearAttractors() noexcept;

  // Global accessibility and hardware-tier policies.
  void SetReducedFlash(bool enabled) noexcept { reducedFlash_ = enabled; }
  [[nodiscard]] bool ReducedFlash() const noexcept { return reducedFlash_; }

  void SetBudgetScale(float scale) noexcept;
  [[nodiscard]] float BudgetScale() const noexcept { return budgetScale_; }

  void SetQualityTier(std::uint8_t tier) noexcept;
  [[nodiscard]] std::uint8_t QualityTier() const noexcept { return qualityTier_; }

  // Adjusts maximum active particle capacity (clamped to [kBlockSize, kMaxBlockCount * kBlockSize]).
  // Note: resizes backing arenas and clears active particles if capacity changes.
  void SetMaxActive(std::uint32_t maxParticles);
  [[nodiscard]] std::uint32_t MaxActive() const noexcept { return maxActiveCap_; }
  [[nodiscard]] std::uint32_t Capacity() const noexcept { return maxBlockCount_ * kBlockSize; }

  // Optional read-only, thread-safe visibility culling predicate (e.g. fog-of-war grid).
  void SetVisibilityPredicate(ParticleVisibilityFn fn, void* userData = nullptr) noexcept {
    visibilityFn_ = fn;
    visibilityUserData_ = userData;
  }
  [[nodiscard]] ParticleVisibilityFn VisibilityPredicate() const noexcept { return visibilityFn_; }
  [[nodiscard]] void* VisibilityUserData() const noexcept { return visibilityUserData_; }

  // Optional dev-time studio preview clock override for preview emitters while paused.
  void SetStudioPreviewClockOverride(float dtSeconds, bool active) noexcept {
    studioPreviewDt_ = dtSeconds;
    studioPreviewClockActive_ = active;
  }
  [[nodiscard]] bool HasStudioPreviewClockOverride() const noexcept { return studioPreviewClockActive_; }
  [[nodiscard]] float StudioPreviewClockDt() const noexcept { return studioPreviewDt_; }

  // Texture & material caches (O(1) generation-checked on steady-state frames).
  void RefreshTextures(AssetManager* assets);
  void RefreshMaterials(MaterialRegistry* materials);
  void RegisterNamedMaterial(std::string_view name, std::uint8_t materialId);
  [[nodiscard]] const TextureSlot* GetTextureSlot(std::uint32_t slotIndex) const noexcept;

  // Thread-safe, lock-free linear drop-on-full burst staging buffer for parallel C++ systems.
  // Phase contract: EnqueueBurst may run concurrently across worker threads during the Simulation
  // phase; DrainPendingBursts runs serially after the ThreadPool barrier joins all sim workers.
  void EnqueueBurst(EffectId id, const BurstParams& params) noexcept;

  // Main-thread handle API.
  std::uint32_t Burst(EffectId id, const BurstParams& params) noexcept;
  ParticleHandle Spawn(EffectId id, const SpawnParams& params) noexcept;
  ParticleHandle Attach(Registry& registry, Entity entity, EffectId id, float offsetX = 0.0F, float offsetY = 0.0F);
  std::uint32_t BurstFromHandle(ParticleHandle handle, float countScale = 1.0F) noexcept;

  [[nodiscard]] bool IsAlive(ParticleHandle handle) const noexcept;
  void SetPos(ParticleHandle handle, float x, float y) noexcept;
  void SetOffset(ParticleHandle handle, float offsetX, float offsetY) noexcept;
  void SetTint(ParticleHandle handle, SDL_FColor tint) noexcept;
  void SetIntensity(ParticleHandle handle, float intensity) noexcept;
  void SetScale(ParticleHandle handle, float scale) noexcept;
  void SetRateScale(ParticleHandle handle, float rateScale) noexcept;
  void SetRotation(ParticleHandle handle, float rotationRad) noexcept;
  void SetAttractor(ParticleHandle handle, AttractorHandle attractor) noexcept;
  void SetAttractorEntity(ParticleHandle handle, std::uint64_t entityId) noexcept;
  void Pause(ParticleHandle handle) noexcept;
  void Resume(ParticleHandle handle) noexcept;
  void Stop(ParticleHandle handle) noexcept;
  void Kill(ParticleHandle handle) noexcept;

  // Generational AttractorPool API (32 slots).
  AttractorHandle AddAttractor(const AttractorDesc& desc) noexcept;
  bool UpdateAttractor(AttractorHandle handle, const AttractorDesc& desc) noexcept;
  bool RemoveAttractor(AttractorHandle handle) noexcept;
  [[nodiscard]] bool IsAttractorAlive(AttractorHandle handle) const noexcept;

  // Telemetry & diagnostic counters.
  [[nodiscard]] std::uint32_t ActiveParticleCount() const noexcept { return activeParticleCount_; }
  [[nodiscard]] std::uint32_t ActiveEmitterCount() const noexcept { return activeEmitterCount_; }
  [[nodiscard]] std::uint32_t ActiveBlockCount() const noexcept {
    return static_cast<std::uint32_t>(activeBlocks_.size());
  }
  [[nodiscard]] std::uint32_t AllocatedBlockCount() const noexcept {
    return static_cast<std::uint32_t>(blocks2D_.size());
  }
  [[nodiscard]] std::uint32_t ActiveHeightBlockCount() const noexcept {
    return maxHeightBlockCount_ - static_cast<std::uint32_t>(freeHeightBlocks_.size());
  }
  [[nodiscard]] std::uint32_t AllocatedVertexQuads() const noexcept {
    return static_cast<std::uint32_t>(vertexScratch_.size() / 4U);
  }
  [[nodiscard]] std::uint32_t MaxVertexQuads() const noexcept { return desiredVertexQuads_; }
  [[nodiscard]] std::uint32_t DroppedBursts() const noexcept { return droppedBursts_.load(std::memory_order_relaxed); }
  [[nodiscard]] std::uint32_t PendingDelayedBurstCount() const noexcept { return delayedBurstCount_; }
  [[nodiscard]] std::uint32_t DroppedQuads() const noexcept { return droppedQuads_; }
  [[nodiscard]] double LastSimUs() const noexcept { return lastSimUs_; }
  [[nodiscard]] double LastRenderUs() const noexcept { return lastRenderUs_; }
  [[nodiscard]] std::uint32_t LastBatchCount() const noexcept { return lastBatchCount_; }
  // Pull-based estimated heap capacity in bytes across particle SoA blocks, vertex scratch, and pools.
  [[nodiscard]] std::size_t GetEstimatedMemoryBytes() const noexcept;
  void ResetTelemetryCounters() noexcept;

  // Shared immutable 15,000-quad (90,000-int) relative index buffer reused across all batches.
  [[nodiscard]] static const std::array<int, kMaxBatchIndices>& SharedQuadIndices() noexcept;

  // Pre-allocated, fixed-capacity uint16_t index list whose Push/Pop/Clear are genuinely noexcept
  // and perform zero heap allocations on hot simulation paths.
  struct FixedIndexList {
    using value_type = std::uint16_t;
    using size_type = std::size_t;
    using iterator = std::uint16_t*;
    using const_iterator = const std::uint16_t*;

    std::vector<std::uint16_t> storage{};
    std::size_t count{0U};

    FixedIndexList() = default;
    ~FixedIndexList() = default;
    FixedIndexList(const FixedIndexList&) = default;
    FixedIndexList& operator=(const FixedIndexList&) = default;
    FixedIndexList(FixedIndexList&& other) noexcept
        : storage(std::move(other.storage)), count(std::exchange(other.count, 0U)) {}
    FixedIndexList& operator=(FixedIndexList&& other) noexcept {
      if (this != &other) {
        storage = std::move(other.storage);
        count = std::exchange(other.count, 0U);
      }
      return *this;
    }

    void ResetCapacity(const std::size_t cap) {
      storage.resize(cap);
      count = 0U;
    }
    void clear() noexcept { count = 0U; }
    [[nodiscard]] bool empty() const noexcept { return count == 0U; }
    [[nodiscard]] std::size_t size() const noexcept { return count; }
    [[nodiscard]] std::size_t capacity() const noexcept { return storage.size(); }
    [[nodiscard]] std::uint16_t* data() noexcept { return storage.data(); }
    [[nodiscard]] const std::uint16_t* data() const noexcept { return storage.data(); }
    [[nodiscard]] std::uint16_t* begin() noexcept { return storage.data(); }
    [[nodiscard]] const std::uint16_t* begin() const noexcept { return storage.data(); }
    [[nodiscard]] std::uint16_t* end() noexcept { return storage.data() + count; }
    [[nodiscard]] const std::uint16_t* end() const noexcept { return storage.data() + count; }
    [[nodiscard]] std::uint16_t& back() noexcept {
      assert(count > 0U);
      return storage[count - 1U];
    }
    [[nodiscard]] std::uint16_t back() const noexcept {
      assert(count > 0U);
      return storage[count - 1U];
    }
    [[nodiscard]] std::uint16_t& operator[](const std::size_t idx) noexcept {
      assert(idx < count);
      return storage[idx];
    }
    [[nodiscard]] std::uint16_t operator[](const std::size_t idx) const noexcept {
      assert(idx < count);
      return storage[idx];
    }
    void push_back(const std::uint16_t value) noexcept {
      assert(count < storage.size());
      if (count < storage.size()) {
        storage[count++] = value;
      }
    }
    void pop_back() noexcept {
      if (count > 0U) {
        --count;
      }
    }
  };

  // Internal simulation & render accessors used by ParticleWorldSim / ParticleWorldRender / tests.
  [[nodiscard]] std::vector<ParticleBlock2D>& Blocks2D() noexcept { return blocks2D_; }
  [[nodiscard]] const std::vector<ParticleBlock2D>& Blocks2D() const noexcept { return blocks2D_; }
  [[nodiscard]] std::vector<ParticleBlockHeight>& BlocksHeight() noexcept { return blocksHeight_; }
  [[nodiscard]] const std::vector<ParticleBlockHeight>& BlocksHeight() const noexcept { return blocksHeight_; }
  [[nodiscard]] std::vector<BlockHeader>& Headers() noexcept { return headers_; }
  [[nodiscard]] const std::vector<BlockHeader>& Headers() const noexcept { return headers_; }
  [[nodiscard]] FixedIndexList& ActiveBlocks() noexcept { return activeBlocks_; }
  [[nodiscard]] const FixedIndexList& ActiveBlocks() const noexcept { return activeBlocks_; }
  [[nodiscard]] std::vector<std::uint16_t>& BlockRemovedCounts() noexcept { return blockRemovedCounts_; }
  [[nodiscard]] std::vector<EmitterSlot>& Emitters() noexcept { return emitters_; }
  [[nodiscard]] const std::vector<EmitterSlot>& Emitters() const noexcept { return emitters_; }
  [[nodiscard]] FixedIndexList& ActiveEmitterSlots() noexcept { return activeEmitterSlots_; }
  [[nodiscard]] const FixedIndexList& ActiveEmitterSlots() const noexcept { return activeEmitterSlots_; }
  [[nodiscard]] std::vector<AttractorSlot>& Attractors() noexcept { return attractors_; }
  [[nodiscard]] const std::vector<AttractorSlot>& Attractors() const noexcept { return attractors_; }
  [[nodiscard]] std::vector<SDL_Vertex>& VertexScratch() noexcept { return vertexScratch_; }
  [[nodiscard]] const std::vector<SDL_Vertex>& VertexScratch() const noexcept { return vertexScratch_; }
  [[nodiscard]] std::vector<RenderBlockRef>& RenderBlockRefs() noexcept { return renderBlockRefs_; }
  [[nodiscard]] std::uint32_t EstimateRequiredVertexQuads() const noexcept;
  void EnsureVertexScratchCapacity(std::uint32_t requiredQuads);
  void EnsureVertexScratchCapacity();

  std::uint32_t DrainPendingBursts() noexcept;
  std::uint32_t StepDelayedBursts(float simDt, float unscaledDt) noexcept;
  std::uint32_t EmitLayerParticles(EffectId effectId, const ParticleEffectDef& effect, std::uint16_t layerIdx,
                                   std::uint16_t emitterSlot, float originX, float originY, float baseRot, float scale,
                                   float radiusOverride, SDL_FColor tint, std::int32_t layerOverride,
                                   std::uint8_t clipId, std::int8_t fixedOverride, bool isStudioPreview,
                                   std::uint32_t count, float speedScale = 1.0F) noexcept;
  void ReleaseBlock(std::uint16_t blockIdx) noexcept;
  void ReclaimEmitterSlot(std::uint16_t slotIdx) noexcept;
  void ApplyBlockRemovedCount(std::uint16_t blockIdx, std::uint16_t removed) noexcept;
  void RecordSimTelemetry(double simUs) noexcept { lastSimUs_ = simUs; }
  void RecordRenderTelemetry(double renderUs, std::uint32_t batchCount) noexcept {
    lastRenderUs_ = renderUs;
    lastBatchCount_ = batchCount;
  }
  void IncrementDroppedQuads(std::uint32_t count = 1U) noexcept { droppedQuads_ += count; }

  // Opaque cached ECS query holder for ParticleEmitterAttachment (owned by ParticleWorldSim).
  struct AttachmentQueryHolder;
  [[nodiscard]] AttachmentQueryHolder* AttachmentQuery() const noexcept { return attachmentQuery_.get(); }
  void SetAttachmentQuery(std::unique_ptr<AttachmentQueryHolder> holder) noexcept;
  void SyncAttachments(Registry& registry);

  // Test helper: shrink vertex scratch quad capacity intentionally to verify overflow handling.
  void SetVertexScratchMaxQuadsForTest(std::uint32_t maxQuads);

  static ParticleWorld& Ensure(Registry& registry, std::uint32_t maxBlocks = kDefaultBlockCount);

 private:
  void AllocateArenas(std::uint32_t maxBlocks, std::uint32_t maxHeightBlocks);
  [[nodiscard]] bool GrowBlocks2D() noexcept;
  [[nodiscard]] EmitterSlot* ResolveEmitter(ParticleHandle handle) noexcept;
  [[nodiscard]] const EmitterSlot* ResolveEmitter(ParticleHandle handle) const noexcept;
  [[nodiscard]] std::uint16_t AcquireBlock(EffectId effectId, const ParticleEffectDef& effect, std::uint16_t layerIdx,
                                           std::uint16_t emitterSlot, std::int32_t renderLayer, SDL_FColor tint,
                                           float scale, float originY, std::uint8_t clipId, bool isFixed,
                                           bool isStudioPreview) noexcept;
  [[nodiscard]] std::uint16_t FindOrAcquireBlock(EffectId effectId, const ParticleEffectDef& effect,
                                                 std::uint16_t layerIdx, std::uint16_t emitterSlot,
                                                 std::int32_t renderLayer, SDL_FColor tint, float scale, float originY,
                                                 std::uint8_t clipId, bool isFixed, bool isStudioPreview) noexcept;
  [[nodiscard]] bool HasStaleCachedMaterial(const MaterialRegistry* materials) const noexcept;
  [[nodiscard]] std::uint32_t ResolveOrInsertTextureSlot(std::string_view assetId, AssetManager* assets);
  void RefreshEffectTextures(ParticleEffectDef& eff, const EffectAuthoringData& auth, AssetManager* assets);
  [[nodiscard]] std::uint8_t ResolveNamedMaterial(const std::string& matName, MaterialRegistry* materials);
  [[nodiscard]] std::uint32_t ComputeEmitAllowance(const EmitterLayerDef& layer, std::uint16_t layerIdx,
                                                   std::uint16_t emitterSlot, std::uint32_t requested) const noexcept;
  void PopulateBlockBatch(const EmitterLayerDef& layer, std::uint16_t blockIdx, std::uint32_t batch, float originX,
                          float originY, float baseRot, float effScale, float radiusOverride,
                          float effSpeedScale) noexcept;
  void QueueDelayedBurst(const DelayedBurst& entry) noexcept;
  [[nodiscard]] std::uint32_t FireDelayedOneShot(const DelayedBurst& entry) noexcept;
  [[nodiscard]] std::uint32_t FireDelayedEmitterBurst(const DelayedBurst& entry, EmitterSlot& em,
                                                      std::uint16_t slotIdx) noexcept;
  [[nodiscard]] float ResolveDelayedBurstDt(EmitterClock clock, bool isStudioPreview, float simDt,
                                            float unscaledDt) const noexcept;
  [[nodiscard]] bool TickSingleDelayedBurst(DelayedBurst& entry, float simDt, float unscaledDt,
                                            std::uint32_t& spawned) noexcept;
  void SyncSingleAttachment(const Registry& registry, Entity entity, ParticleEmitterAttachment& att) noexcept;
  void SyncEmitterOwnersAndAttractors(const Registry& registry) noexcept;
  void ConfigureAttachedEmitter(ParticleHandle handle, bool stopOnDestroy) noexcept;
  ParticleHandle UpdateExistingAttachment(Entity entity, ParticleEmitterAttachment& existing, EffectId id, float wx,
                                          float wy, float offsetX, float offsetY) noexcept;
  [[nodiscard]] bool CheckEmitterOwnerAlive(const Registry& registry, std::uint16_t slotIdx,
                                            const EmitterSlot& em) noexcept;
  void UnlinkBlockFromEmitter(std::uint16_t blockIdx) noexcept;

  ParticleEffectRegistry effects_{};

  std::uint32_t maxBlockCount_ = kDefaultBlockCount;
  std::uint32_t maxHeightBlockCount_ = kDefaultHeightBlockCount;
  std::uint32_t maxActiveCap_ = kDefaultBlockCount * kBlockSize;
  std::uint32_t activeParticleCount_ = 0U;
  std::uint32_t activeEmitterCount_ = 0U;
  std::uint32_t rngState_ = kDefaultSeed;

  std::vector<ParticleBlock2D> blocks2D_{};
  std::vector<ParticleBlockHeight> blocksHeight_{};
  std::vector<BlockHeader> headers_{};
  std::vector<std::uint16_t> blockRemovedCounts_{};
  FixedIndexList freeBlocks_{};
  FixedIndexList freeHeightBlocks_{};
  FixedIndexList activeBlocks_{};
  std::vector<RenderBlockRef> renderBlockRefs_{};

  std::vector<EmitterSlot> emitters_{};
  FixedIndexList freeEmitterSlots_{};
  FixedIndexList activeEmitterSlots_{};

  std::vector<AttractorSlot> attractors_{};
  FixedIndexList freeAttractorSlots_{};

  std::vector<QueuedBurst> pendingBursts_{};
  std::vector<DelayedBurst> delayedBursts_{};
  std::atomic<std::uint32_t> writeCursor_{0U};
  std::atomic<std::uint32_t> droppedBursts_{0U};

  std::vector<SDL_Vertex> vertexScratch_{};
  std::uint32_t desiredVertexQuads_ = kDefaultMaxQuads;
  std::uint32_t delayedBurstCount_ = 0U;

  std::vector<TextureSlot> textureSlots_{};
  std::uint32_t textureSlotCount_ = 0U;
  std::uint64_t lastTextureGeneration_ = 0ULL;
  std::uint64_t lastEffectGenForTex_ = 0ULL;
  bool warnedTextureSlotsFull_ = false;

  std::unordered_map<std::string, std::uint8_t> namedMaterials_{};
  std::uint64_t lastEffectGenForMat_ = 0ULL;
  std::uint64_t materialMapVersion_ = 1ULL;
  std::uint64_t lastMaterialMapVersion_ = 0ULL;

  ParticleVisibilityFn visibilityFn_ = nullptr;
  void* visibilityUserData_ = nullptr;

  float budgetScale_ = 1.0F;
  float studioPreviewDt_ = 0.0F;
  double lastSimUs_ = 0.0;
  double lastRenderUs_ = 0.0;
  std::uint32_t lastBatchCount_ = 0U;
  std::uint32_t droppedQuads_ = 0U;
  std::uint8_t qualityTier_ = 3U;
  bool reducedFlash_ = false;
  bool studioPreviewClockActive_ = false;

  std::unique_ptr<AttachmentQueryHolder> attachmentQuery_{};
};

// Keep ParticleWorld lightweight on the stack (safe on 1 MB Windows stacks).
static_assert(sizeof(ParticleWorld) <= 4096U);

}  // namespace octarine::particles
