#pragma once

#include <cmath>

#include "Components/AnimationComponent.h"
#include "Components/SpriteComponent.h"
#include "ECS/Registry.h"

class AnimationSystem {
 public:
  // Low per-entity kernel cost: stay serial below 32,768 entities to avoid ThreadPool wake cost.
  static constexpr size_t kParallelSerialThreshold = 32768;

  bool Prepare(Registry* registry) {
    paused_ = registry->IsPaused();
    return !paused_;
  }

  void operator()(const float deltaTime, SpriteComponent& sprite, AnimationComponent& animation) const {
    if (paused_) return;
    if (animation.numFrames <= 0 || animation.frameRateSpeed <= 0 || animation.isFinished) {
      return;
    }

    UpdateAnimationState(animation, deltaTime);

    sprite.srcRect.x = static_cast<float>(animation.currentFrame) * sprite.width;
    // sprite.srcRect.y = animation.currentFrame * sprite.height;
  }

 private:
  void UpdateAnimationState(AnimationComponent& animation, const float deltaTime) const {
    animation.frameTimer += deltaTime;
    const double timePerFrame = 1.0f / static_cast<double>(animation.frameRateSpeed);

    if (animation.frameTimer >= timePerFrame) {
      const int framesToAdvance = static_cast<int>(animation.frameTimer / timePerFrame);

      if (animation.shouldLoop) {
        animation.currentFrame = (animation.currentFrame + framesToAdvance) % animation.numFrames;
      } else {
        animation.currentFrame = std::min(animation.currentFrame + framesToAdvance, animation.numFrames - 1);
        if (animation.currentFrame >= animation.numFrames - 1) {
          animation.isFinished = true;
        }
      }

      if (animation.shouldLoop) {
        animation.frameTimer = static_cast<float>(std::fmod(animation.frameTimer, timePerFrame));
      } else if (animation.isFinished) {
        animation.frameTimer = 0.0f;
      }
    }
  }

  bool paused_ = false;
};