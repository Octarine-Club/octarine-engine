#include "Systems/ParticleSimulationSystem.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "AssetManager/AssetManager.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/PositionComponent.h"

namespace {

constexpr float kMinParticleLifetime = 0.001f;
constexpr float kMaxParticleStepDt = 0.25f;

[[nodiscard]] std::uint64_t HashAssetIdFnv1a(const std::string_view str) noexcept {
  std::uint64_t hash = 14695981039346656037ull;
  for (const char ch : str) {
    hash ^= static_cast<std::uint8_t>(ch);
    hash *= 1099511628211ull;
  }
  return hash;
}

[[nodiscard]] glm::vec2 ResolveEmitterOrigin(const Registry& registry, const Entity entity,
                                             const ParticleEmitterComponent& emitter) noexcept {
  glm::vec2 pos{0.0f, 0.0f};
  if (const auto* global = registry.TryGetComponentPtr<GlobalTransformComponent>(entity)) {
    pos = global->position;
  } else if (const auto* local = registry.TryGetComponentPtr<PositionComponent>(entity)) {
    pos = local->value;
  }
  pos.x += emitter.offsetX;
  pos.y += emitter.offsetY;
  return pos;
}

void RefreshTextureSlot(ParticlePool::TextureSlot& slot, AssetManager* assets, const std::string_view assetId,
                        const std::uint64_t gen) noexcept {
  slot.generation = gen;
  if (assets == nullptr) {
    slot.texture = nullptr;
    slot.srcRect = {0.0f, 0.0f, 0.0f, 0.0f};
    return;
  }
  const std::string idStr(assetId);
  slot.texture = assets->GetTexture(idStr);
  if (const auto slice = assets->GetAtlasSlice(idStr); slice.has_value()) {
    slot.srcRect = *slice;
  } else if (slot.texture != nullptr) {
    float w = 0.0f;
    float h = 0.0f;
    SDL_GetTextureSize(slot.texture, &w, &h);
    slot.srcRect = {0.0f, 0.0f, w, h};
  } else {
    slot.srcRect = {0.0f, 0.0f, 0.0f, 0.0f};
  }
}

}  // namespace

ParticlePool::ParticlePool(const std::uint32_t capacity) { ResetCapacity(capacity); }

void ParticlePool::ResetCapacity(const std::uint32_t capacity) {
  capacity_ = capacity;
  activeCount_ = 0;

  x_.assign(capacity, 0.0f);
  y_.assign(capacity, 0.0f);
  vx_.assign(capacity, 0.0f);
  vy_.assign(capacity, 0.0f);
  gravityX_.assign(capacity, 0.0f);
  gravityY_.assign(capacity, 0.0f);
  drag_.assign(capacity, 0.0f);
  age_.assign(capacity, 0.0f);
  lifetime_.assign(capacity, 1.0f);
  startSize_.assign(capacity, 1.0f);
  endSize_.assign(capacity, 0.0f);
  startR_.assign(capacity, 255);
  startG_.assign(capacity, 255);
  startB_.assign(capacity, 255);
  startAlpha_.assign(capacity, 255);
  endR_.assign(capacity, 255);
  endG_.assign(capacity, 255);
  endB_.assign(capacity, 255);
  endAlpha_.assign(capacity, 0);
  rotation_.assign(capacity, 0.0f);
  angularVel_.assign(capacity, 0.0f);
  textureId_.assign(capacity, 0);
  layer_.assign(capacity, 0);
  blendMode_.assign(capacity, 0);
  materialId_.assign(capacity, 0);
  isFixed_.assign(capacity, 0);
  ownerEntity_.assign(capacity, 0);
}

void ParticlePool::ClearAll() noexcept {
  activeCount_ = 0;
  for (std::uint32_t i = 0; i < textureCount_; ++i) {
    textures_[i].assetId.clear();
    textures_[i].assetHash = 0;
    textures_[i].texture = nullptr;
    textures_[i].srcRect = {0.0f, 0.0f, 0.0f, 0.0f};
    textures_[i].generation = 0;
  }
  textureCount_ = 0;
  lastTextureGeneration_ = 0;
}

void ParticlePool::SetSeed(const std::uint32_t seed) noexcept { rngState_ = (seed != 0u) ? seed : 0x9E3779B9u; }

std::uint32_t ParticlePool::NextRandomU32() noexcept {
  std::uint32_t s = rngState_;
  if (s == 0u) {
    s = 0x9E3779B9u;
  }
  s ^= s << 13;
  s ^= s >> 17;
  s ^= s << 5;
  rngState_ = s;
  return s;
}

float ParticlePool::NextFloat01() noexcept {
  constexpr float kInvTwoTo24 = 1.0f / 16777216.0f;
  return static_cast<float>(NextRandomU32() >> 8) * kInvTwoTo24;
}

float ParticlePool::NextRange(const float lo, const float hi) noexcept {
  if (hi <= lo) {
    return lo;
  }
  return lo + (NextFloat01() * (hi - lo));
}

void ParticlePool::CopySlot(const std::uint32_t src, const std::uint32_t dst) noexcept {
  x_[dst] = x_[src];
  y_[dst] = y_[src];
  vx_[dst] = vx_[src];
  vy_[dst] = vy_[src];
  gravityX_[dst] = gravityX_[src];
  gravityY_[dst] = gravityY_[src];
  drag_[dst] = drag_[src];
  age_[dst] = age_[src];
  lifetime_[dst] = lifetime_[src];
  startSize_[dst] = startSize_[src];
  endSize_[dst] = endSize_[src];
  startR_[dst] = startR_[src];
  startG_[dst] = startG_[src];
  startB_[dst] = startB_[src];
  startAlpha_[dst] = startAlpha_[src];
  endR_[dst] = endR_[src];
  endG_[dst] = endG_[src];
  endB_[dst] = endB_[src];
  endAlpha_[dst] = endAlpha_[src];
  rotation_[dst] = rotation_[src];
  angularVel_[dst] = angularVel_[src];
  textureId_[dst] = textureId_[src];
  layer_[dst] = layer_[src];
  blendMode_[dst] = blendMode_[src];
  materialId_[dst] = materialId_[src];
  isFixed_[dst] = isFixed_[src];
  ownerEntity_[dst] = ownerEntity_[src];
}

std::uint32_t ParticlePool::CountActiveForOwner(const std::uint64_t ownerEntityId) const noexcept {
  if (ownerEntityId == 0u) {
    return 0u;
  }
  std::uint32_t live = 0u;
  for (std::uint32_t i = 0; i < activeCount_; ++i) {
    if (ownerEntity_[i] == ownerEntityId) {
      ++live;
    }
  }
  return live;
}

std::uint32_t ParticlePool::Emit(const float originX, const float originY, const ParticleEmitterComponent& config,
                                 const std::uint32_t count, const std::uint64_t ownerEntityId) noexcept {
  if (count == 0u || activeCount_ >= capacity_) {
    return 0u;
  }

  const std::uint32_t available = capacity_ - activeCount_;
  std::uint32_t emitCount = std::min(count, available);
  if (config.maxParticles > 0u) {
    if (ownerEntityId != 0u) {
      const std::uint32_t live = CountActiveForOwner(ownerEntityId);
      const std::uint32_t emitterRemaining = (live < config.maxParticles) ? (config.maxParticles - live) : 0u;
      emitCount = std::min(emitCount, emitterRemaining);
    } else {
      emitCount = std::min(emitCount, config.maxParticles);
    }
  }
  if (emitCount == 0u) {
    return 0u;
  }

  const auto blend = static_cast<std::uint8_t>(config.blendMode);
  const auto fixedFlag = static_cast<std::uint8_t>(config.isFixed ? 1u : 0u);
  const float minLife = std::max(kMinParticleLifetime, config.minLifetime);
  const float maxLife = std::max(minLife, config.maxLifetime);

  for (std::uint32_t n = 0; n < emitCount; ++n) {
    const std::uint32_t idx = activeCount_++;
    float px = originX;
    float py = originY;
    if (config.spawnRadius > 0.0f) {
      const float rAngle = NextFloat01() * 6.2831853f;
      const float rDist = std::sqrt(NextFloat01()) * config.spawnRadius;
      px += std::cos(rAngle) * rDist;
      py += std::sin(rAngle) * rDist;
    }

    const float angle = NextRange(config.minAngleRad, config.maxAngleRad);
    const float speed = NextRange(config.minSpeed, config.maxSpeed);

    x_[idx] = px;
    y_[idx] = py;
    vx_[idx] = std::cos(angle) * speed;
    vy_[idx] = std::sin(angle) * speed;
    gravityX_[idx] = config.gravityX;
    gravityY_[idx] = config.gravityY;
    drag_[idx] = std::max(0.0f, config.drag);
    age_[idx] = 0.0f;
    lifetime_[idx] = NextRange(minLife, maxLife);
    startSize_[idx] = std::max(0.0f, config.startSize);
    endSize_[idx] = std::max(0.0f, config.endSize);
    startR_[idx] = config.startR;
    startG_[idx] = config.startG;
    startB_[idx] = config.startB;
    startAlpha_[idx] = config.startAlpha;
    endR_[idx] = config.endR;
    endG_[idx] = config.endG;
    endB_[idx] = config.endB;
    endAlpha_[idx] = config.endAlpha;
    rotation_[idx] = NextRange(config.minRotation, config.maxRotation);
    angularVel_[idx] = NextRange(config.minAngularVel, config.maxAngularVel);
    textureId_[idx] = config.textureId;
    layer_[idx] = config.layer;
    blendMode_[idx] = blend;
    materialId_[idx] = config.materialId;
    isFixed_[idx] = fixedFlag;
    ownerEntity_[idx] = ownerEntityId;
  }

  return emitCount;
}

void ParticlePool::Step(const float dt) noexcept {
  if (activeCount_ == 0u || !std::isfinite(dt) || dt <= 0.0f) {
    return;
  }
  const float stepDt = std::min(dt, kMaxParticleStepDt);

  std::uint32_t i = 0;
  while (i < activeCount_) {
    const float nextAge = age_[i] + stepDt;
    if (nextAge >= lifetime_[i]) {
      --activeCount_;
      if (i < activeCount_) {
        CopySlot(activeCount_, i);
      }
      continue;
    }

    age_[i] = nextAge;
    float vx = vx_[i] + (gravityX_[i] * stepDt);
    float vy = vy_[i] + (gravityY_[i] * stepDt);
    const float d = drag_[i];
    if (d > 0.0f) {
      const float damp = std::max(0.0f, 1.0f - (d * stepDt));
      vx *= damp;
      vy *= damp;
    }
    vx_[i] = vx;
    vy_[i] = vy;
    x_[i] += vx * stepDt;
    y_[i] += vy * stepDt;
    rotation_[i] += angularVel_[i] * stepDt;
    ++i;
  }
}

std::uint32_t ParticlePool::ResolveTexture(AssetManager* assets, const std::string_view assetId) {
  if (assetId.empty()) {
    return 0u;
  }
  const std::uint64_t hash = HashAssetIdFnv1a(assetId);
  const std::uint64_t gen = (assets != nullptr) ? assets->TextureGeneration() : 0u;

  for (std::uint32_t i = 0; i < textureCount_; ++i) {
    if (textures_[i].assetHash == hash && textures_[i].assetId == assetId) {
      if (textures_[i].generation != gen) {
        RefreshTextureSlot(textures_[i], assets, assetId, gen);
      }
      return i + 1u;
    }
  }

  if (textureCount_ >= kMaxTextures) {
    return 0u;
  }
  TextureSlot& slot = textures_[textureCount_];
  slot.assetId = std::string(assetId);
  slot.assetHash = hash;
  RefreshTextureSlot(slot, assets, assetId, gen);
  lastTextureGeneration_ = gen;
  ++textureCount_;
  return textureCount_;
}

void ParticlePool::RefreshTextures(AssetManager* assets) noexcept {
  if (assets == nullptr || textureCount_ == 0u) {
    return;
  }
  const std::uint64_t gen = assets->TextureGeneration();
  if (gen == lastTextureGeneration_) {
    return;
  }
  for (std::uint32_t i = 0; i < textureCount_; ++i) {
    if (!textures_[i].assetId.empty()) {
      RefreshTextureSlot(textures_[i], assets, textures_[i].assetId, gen);
    }
  }
  lastTextureGeneration_ = gen;
}

const ParticlePool::TextureSlot* ParticlePool::GetTextureSlot(const std::uint32_t textureId) const noexcept {
  if (textureId == 0u || textureId > textureCount_) {
    return nullptr;
  }
  return &textures_[textureId - 1u];
}

ParticlePool& ParticlePool::Ensure(Registry& registry, const std::uint32_t defaultCapacity) {
  if (auto* existing = registry.TryGet<ParticlePool>()) {
    return *existing;
  }
  return registry.Set<ParticlePool>(ParticlePool(defaultCapacity));
}

namespace {

void StepParticleEmitter(Registry& registry, ParticlePool& pool, AssetManager* assets, const Entity entity,
                         ParticleEmitterComponent& emitter, const float dt) {
  if (emitter.textureId == 0u && !emitter.textureAssetId.empty()) {
    emitter.textureId = pool.ResolveTexture(assets, emitter.textureAssetId);
  }

  const bool hasBurst = emitter.burstCount > 0u;
  const bool hasContinuous = emitter.enabled && emitter.emissionRate > 0.0f && dt > 0.0f;
  if (!hasBurst && !hasContinuous) {
    return;
  }

  const glm::vec2 origin = ResolveEmitterOrigin(registry, entity, emitter);
  const std::uint64_t ownerId = entity.id;
  if (hasBurst) {
    static_cast<void>(pool.Emit(origin.x, origin.y, emitter, emitter.burstCount, ownerId));
    emitter.burstCount = 0u;
    if (emitter.oneShot) {
      emitter.enabled = false;
    }
  }

  if (emitter.enabled && emitter.emissionRate > 0.0f && dt > 0.0f) {
    emitter.emissionAccumulator += emitter.emissionRate * dt;
    const auto toEmit = static_cast<std::uint32_t>(emitter.emissionAccumulator);
    if (toEmit > 0u) {
      emitter.emissionAccumulator -= static_cast<float>(toEmit);
      static_cast<void>(pool.Emit(origin.x, origin.y, emitter, toEmit, ownerId));
    }
  }
}

}  // namespace

void ParticleSimulationSystem::operator()(const ContextFacade& context) {
  Registry* registry = context.GetRegistry();
  if (registry == nullptr) {
    return;
  }
  auto* pool = registry->TryGet<ParticlePool>();
  if (pool == nullptr) {
    return;
  }

  const float rawDt = context.GetDeltaTime();
  const float dt = (std::isfinite(rawDt) && rawDt > 0.0f) ? std::min(rawDt, kMaxParticleStepDt) : 0.0f;
  auto* assets = registry->TryGet<AssetManager>();
  pool->RefreshTextures(assets);

  if (!emitterQuery_ && registry->TryComponent<ParticleEmitterComponent>().has_value()) {
    emitterQuery_ = registry->CreateQuery<ParticleEmitterComponent>();
  }
  if (emitterQuery_) {
    emitterQuery_->Update();
    emitterQuery_->ForEach([registry, pool, assets, dt](const Entity entity, ParticleEmitterComponent& emitter) {
      StepParticleEmitter(*registry, *pool, assets, entity, emitter, dt);
    });
  }

  pool->Step(dt);
}
