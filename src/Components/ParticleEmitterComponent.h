#pragma once

#include <cstdint>
#include <string>

#include "General/BlendMode.h"
#include "General/Constants.h"

// Declarative configuration for a 2D particle emitter attached to an ECS entity.
// Actual live particles are stored in the contiguous SoA ParticlePool singleton so
// emitters do not spawn per-particle entities or allocate per-frame heap memory.
struct ParticleEmitterComponent {
  std::string textureAssetId{};

  float emissionRate = 0.0f;
  float emissionAccumulator = 0.0f;
  std::uint32_t burstCount = 0;
  std::uint32_t maxParticles = 0;  // 0 = unbounded up to pool capacity

  float offsetX = 0.0f;
  float offsetY = 0.0f;
  float spawnRadius = 0.0f;

  float minSpeed = 20.0f;
  float maxSpeed = 80.0f;
  float minAngleRad = 0.0f;
  float maxAngleRad = 6.2831853f;
  float gravityX = 0.0f;
  float gravityY = 0.0f;
  float drag = 0.0f;

  float minLifetime = 0.3f;
  float maxLifetime = 0.8f;
  float startSize = 4.0f;
  float endSize = 0.0f;

  float minRotation = 0.0f;
  float maxRotation = 0.0f;
  float minAngularVel = 0.0f;
  float maxAngularVel = 0.0f;

  std::uint32_t textureId = 0;  // 0 = untextured solid quad
  int layer = 50;

  std::uint8_t startR = Constants::kUint8Max;
  std::uint8_t startG = Constants::kUint8Max;
  std::uint8_t startB = Constants::kUint8Max;
  std::uint8_t startAlpha = Constants::kUint8Max;

  std::uint8_t endR = Constants::kUint8Max;
  std::uint8_t endG = Constants::kUint8Max;
  std::uint8_t endB = Constants::kUint8Max;
  std::uint8_t endAlpha = 0;

  octarine::BlendMode blendMode = octarine::BlendMode::Blend;
  std::uint8_t materialId = 0;
  bool enabled = true;
  bool oneShot = false;
  bool isFixed = false;
};
