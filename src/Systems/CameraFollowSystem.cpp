#include "Systems/CameraFollowSystem.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "Components/GlobalTransformComponent.h"
#include "Game/GameConfig.h"
#include "General/Constants.h"

namespace {

constexpr float kMinKickDecay = 0.1f;
constexpr float kMaxKickDecay = 120.0f;
constexpr float kKickSnapEpsilon = 1e-4f;
constexpr float kMaxStepDt = 0.25f;

constexpr uint32_t kNoiseSeedX = 0x1A2B3C4Du;
constexpr uint32_t kNoiseSeedY = 0x5E6F7A8Bu;
constexpr uint32_t kNoiseSeedRot = 0x9C0D1E2Fu;

[[nodiscard]] float HashLattice1D(const int32_t cell, const uint32_t seed) noexcept {
  uint32_t h = static_cast<uint32_t>(cell) * 0x27D4EB2Du ^ seed;
  h ^= h >> 15u;
  h *= 0x85EBCA6Bu;
  h ^= h >> 13u;
  h *= 0xC2B2AE35u;
  h ^= h >> 16u;
  constexpr float kInvHalfMax = 1.0f / 2147483648.0f;
  return (static_cast<float>(h) * kInvHalfMax) - 1.0f;
}

// Smooth C1 deterministic 1D value noise in [-1, 1] without touching SimRandom.
[[nodiscard]] float SmoothNoise1D(const float t, const uint32_t seed) noexcept {
  const float fl = std::floor(t);
  const auto i0 = static_cast<int32_t>(fl);
  const float frac = t - fl;
  const float u = frac * frac * (3.0f - (2.0f * frac));
  const float v0 = HashLattice1D(i0, seed);
  const float v1 = HashLattice1D(i0 + 1, seed);
  return v0 + ((v1 - v0) * u);
}

void StepCriticallyDampedAxis(float& pos, float& vel, const float omega, const float dt) noexcept {
  const float decayFactor = std::exp(-omega * dt);
  const float combined = vel + (omega * pos);
  pos = (pos + (combined * dt)) * decayFactor;
  vel = (vel - (combined * omega * dt)) * decayFactor;
  if (std::abs(pos) < kKickSnapEpsilon && std::abs(vel) < kKickSnapEpsilon) {
    pos = 0.0f;
    vel = 0.0f;
  }
}

}  // namespace

void CameraShakeState::AddTrauma(const float amount) noexcept {
  if (!std::isfinite(amount) || amount <= 0.0f) {
    return;
  }
  trauma = std::clamp(trauma + amount, 0.0f, 1.0f);
}

void CameraShakeState::AddKick(const float dx, const float dy, const float decay) noexcept {
  if (std::isfinite(dx)) {
    kickX += dx;
  }
  if (std::isfinite(dy)) {
    kickY += dy;
  }
  if (std::isfinite(decay) && decay > 0.0f) {
    kickDecay = std::clamp(decay, kMinKickDecay, kMaxKickDecay);
  }
}

void CameraShakeState::SetShakeScale(const float scale) noexcept {
  if (!std::isfinite(scale)) {
    return;
  }
  shakeScale = std::clamp(scale, 0.0f, 1.0f);
}

void CameraShakeState::Reset() noexcept {
  trauma = 0.0f;
  kickX = 0.0f;
  kickY = 0.0f;
  kickVelX = 0.0f;
  kickVelY = 0.0f;
  offsetX = 0.0f;
  offsetY = 0.0f;
  rotationRad = 0.0f;
  clockSec = 0.0f;
  appliedOffsetX = 0.0f;
  appliedOffsetY = 0.0f;
}

void CameraShakeState::Update(const float dt) noexcept {
  const float safeDt = (std::isfinite(dt) && dt > 0.0f) ? std::min(dt, kMaxStepDt) : 0.0f;
  clockSec += safeDt;

  if (safeDt > 0.0f) {
    const float decayRate = std::max(0.0f, traumaDecay);
    trauma = std::max(0.0f, trauma - (decayRate * safeDt));

    const float omega = std::clamp(kickDecay, kMinKickDecay, kMaxKickDecay);
    if (kickX != 0.0f || kickVelX != 0.0f) {
      StepCriticallyDampedAxis(kickX, kickVelX, omega, safeDt);
    }
    if (kickY != 0.0f || kickVelY != 0.0f) {
      StepCriticallyDampedAxis(kickY, kickVelY, omega, safeDt);
    }
  }

  const float scale = std::clamp(shakeScale, 0.0f, 1.0f);
  if (scale <= 0.0f) {
    offsetX = 0.0f;
    offsetY = 0.0f;
    rotationRad = 0.0f;
    return;
  }

  const float intensity = trauma * trauma * scale;
  const float sampleT = clockSec * std::max(0.0f, noiseFrequency);
  const float shakeX = SmoothNoise1D(sampleT, kNoiseSeedX) * maxOffsetPx * intensity;
  const float shakeY = SmoothNoise1D(sampleT, kNoiseSeedY) * maxOffsetPx * intensity;

  offsetX = shakeX + (kickX * scale);
  offsetY = shakeY + (kickY * scale);
  rotationRad = SmoothNoise1D(sampleT, kNoiseSeedRot) * maxRotationRad * intensity;
}

CameraShakeState& CameraShakeState::Ensure(Registry& registry) {
  if (auto* existing = registry.TryGet<CameraShakeState>()) {
    return *existing;
  }
  return registry.Set<CameraShakeState>(CameraShakeState{});
}

void CameraFollowSystem::ApplyShakeOffset(CameraComponent& camera, const CameraShakeState& shake) noexcept {
  camera.viewport.x += shake.offsetX;
  camera.viewport.y += shake.offsetY;
}

void CameraFollowSystem::operator()(const ContextFacade& context, const PositionComponent& position,
                                    const CameraFollowComponent& /*follow*/) const {
  auto* registry = context.GetRegistry();
  auto& camera = registry->Get<CameraComponent>();
  auto& viewport = camera.viewport;
  const auto& gameConfig = registry->Get<GameConfig>();
  const float zoom = camera.zoom > 0.001f ? camera.zoom : 1.0f;

  viewport.w = static_cast<float>(gameConfig.windowWidth) / zoom;
  viewport.h = static_cast<float>(gameConfig.windowHeight) / zoom;

  glm::vec2 targetPos = position.value;
  const Entity entity = context.GetEntity();
  if (registry->IsAlive(entity)) {
    const auto [archetype, chunkIdx, indexInChunk] = registry->GetEntityLocation(entity);
    const auto globalOpt = registry->TryComponent<GlobalTransformComponent>();
    if (archetype != nullptr && globalOpt.has_value()) {
      if (const auto* globalArr =
              archetype->TryGetComponentArray<GlobalTransformComponent>(chunkIdx, globalOpt->GetId())) {
        targetPos = globalArr[indexInChunk].position;
      }
    }
  }

  viewport.x = targetPos.x - viewport.w / Constants::kTwo;
  viewport.y = targetPos.y - viewport.h / Constants::kTwo;

  const float maxX = std::max(0.0f, gameConfig.playableAreaWidth - viewport.w);
  const float maxY = std::max(0.0f, gameConfig.playableAreaHeight - viewport.h);
  viewport.x = std::clamp(viewport.x, 0.0f, maxX);
  viewport.y = std::clamp(viewport.y, 0.0f, maxY);

  // CameraFollowSystem overwrote viewport directly; clear applied shake delta so
  // CameraShakeSystem applies this frame's offset cleanly without double-subtracting.
  if (auto* shake = registry->TryGet<CameraShakeState>()) {
    shake->appliedOffsetX = 0.0f;
    shake->appliedOffsetY = 0.0f;
  }
}

void CameraShakeSystem::operator()(const ContextFacade& context) const {
  auto* registry = context.GetRegistry();
  if (registry == nullptr) {
    return;
  }
  auto* shake = registry->TryGet<CameraShakeState>();
  if (shake == nullptr) {
    return;
  }
  auto* camera = registry->TryGet<CameraComponent>();
  if (camera != nullptr) {
    camera->viewport.x -= shake->appliedOffsetX;
    camera->viewport.y -= shake->appliedOffsetY;
  }
  shake->Update(context.GetDeltaTime());
  if (camera != nullptr) {
    CameraFollowSystem::ApplyShakeOffset(*camera, *shake);
    shake->appliedOffsetX = shake->offsetX;
    shake->appliedOffsetY = shake->offsetY;
  } else {
    shake->appliedOffsetX = 0.0f;
    shake->appliedOffsetY = 0.0f;
  }
}
