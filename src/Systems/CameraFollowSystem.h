#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "Components/CameraComponents.h"
#include "Components/CameraFollowComponent.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/PositionComponent.h"
#include "ECS/Registry.h"

// Presentation-only camera trauma/shake and damped directional kick state.
// Stored as a Registry singleton so Lua bindings and CameraFollowSystem share it
// without mutating any gameplay entity TransformComponent / PositionComponent.
struct CameraShakeState {
  float trauma = 0.0f;
  float traumaDecay = 1.5f;
  float maxOffsetPx = 16.0f;
  float maxRotationRad = 0.03f;
  float noiseFrequency = 28.0f;
  float shakeScale = 1.0f;

  // Damped spring directional kick state (critically damped analytical spring).
  float kickX = 0.0f;
  float kickY = 0.0f;
  float kickVelX = 0.0f;
  float kickVelY = 0.0f;
  float kickDecay = 14.0f;

  // Presentation-only outputs computed by Update(dt).
  float offsetX = 0.0f;
  float offsetY = 0.0f;
  float rotationRad = 0.0f;
  float clockSec = 0.0f;

  // Tracks the offset currently applied to CameraComponent::viewport so static / Lua-driven
  // cameras undo the previous frame's shake offset without drifting.
  float appliedOffsetX = 0.0f;
  float appliedOffsetY = 0.0f;

  void AddTrauma(float amount) noexcept;
  void AddKick(float dx, float dy, float decay = 0.0f) noexcept;
  void SetShakeScale(float scale) noexcept;
  void Reset() noexcept;
  void Update(float dt) noexcept;

  [[nodiscard]] float GetTrauma() const noexcept { return trauma; }
  [[nodiscard]] float GetShakeScale() const noexcept { return shakeScale; }

  static CameraShakeState& Ensure(Registry& registry);
};

class CameraFollowSystem {
 public:
  void operator()(const ContextFacade& context, const PositionComponent& position,
                  const CameraFollowComponent& follow) const;

  // Applies the current Presentation visual shake offset to a CameraComponent viewport.
  static void ApplyShakeOffset(CameraComponent& camera, const CameraShakeState& shake) noexcept;
};

// Presentation-phase bulk system that advances CameraShakeState and applies its visual
// offset exactly once per frame regardless of whether 0, 1, or N CameraFollowComponent
// entities exist in the scene.
class CameraShakeSystem {
 public:
  void operator()(const ContextFacade& context) const;
};
