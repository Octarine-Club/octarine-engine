#pragma once

#include "Components/PositionComponent.h"
#include "Components/RigidBodyComponent.h"
#include "ECS/Registry.h"

class VelocityIntegrationSystem {
 public:
  // Trivial 2-float FMA kernel: stay serial below 32,768 entities to avoid ThreadPool wake cost.
  static constexpr size_t kParallelSerialThreshold = 32768;

  bool Prepare(Registry* registry) {
    paused_ = registry->IsPaused();
    return !paused_;
  }

  void operator()(const float deltaTime, PositionComponent& position, const RigidBodyComponent& rigidBody) const {
    if (paused_) return;
    position.value.x += rigidBody.velocity.x * deltaTime;
    position.value.y += rigidBody.velocity.y * deltaTime;
  }

 private:
  bool paused_ = false;
};
