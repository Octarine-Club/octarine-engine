#pragma once

#include <SDL3/SDL.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "Components/ParticleEmitterComponent.h"
#include "ECS/Query.h"
#include "ECS/Registry.h"

class AssetManager;

// Pre-allocated Structure-of-Arrays (SoA) 2D particle pool with zero per-frame heap
// allocations and an isolated xorshift32 PRNG (never consumes SimRandom).
class ParticlePool {
 public:
  static constexpr std::uint32_t kDefaultCapacity = 32768;
  static constexpr std::uint32_t kMaxTextures = 256;

  struct TextureSlot {
    std::string assetId{};
    std::uint64_t assetHash = 0;
    SDL_Texture* texture = nullptr;
    SDL_FRect srcRect{0.0f, 0.0f, 0.0f, 0.0f};
    std::uint64_t generation = 0;
  };

  explicit ParticlePool(std::uint32_t capacity = kDefaultCapacity);

  void ResetCapacity(std::uint32_t capacity);
  void Clear() noexcept { activeCount_ = 0; }
  void ClearAll() noexcept;
  void SetSeed(std::uint32_t seed) noexcept;

  // Emits up to `count` particles into the pre-allocated SoA buffers.
  // When `ownerEntityId != 0` and `config.maxParticles > 0`, enforces `maxParticles` across
  // all live particles belonging to that emitter without heap allocation.
  std::uint32_t Emit(float originX, float originY, const ParticleEmitterComponent& config, std::uint32_t count,
                     std::uint64_t ownerEntityId = 0) noexcept;

  // Advances all active particles by `dt` seconds and compacts expired slots via swap-with-last.
  void Step(float dt) noexcept;

  // Resolves an assetId into a 1-based texture slot index (0 = untextured solid quad).
  std::uint32_t ResolveTexture(AssetManager* assets, std::string_view assetId);
  void RefreshTextures(AssetManager* assets) noexcept;
  [[nodiscard]] const TextureSlot* GetTextureSlot(std::uint32_t textureId) const noexcept;
  [[nodiscard]] std::uint32_t CountActiveForOwner(std::uint64_t ownerEntityId) const noexcept;

  [[nodiscard]] std::uint32_t ActiveCount() const noexcept { return activeCount_; }
  [[nodiscard]] std::uint32_t Capacity() const noexcept { return capacity_; }
  [[nodiscard]] std::uint32_t RngState() const noexcept { return rngState_; }

  // Direct read-only SoA spans for tight presentation loops (RenderParticleSystem).
  [[nodiscard]] const float* X() const noexcept { return x_.data(); }
  [[nodiscard]] const float* Y() const noexcept { return y_.data(); }
  [[nodiscard]] const float* Age() const noexcept { return age_.data(); }
  [[nodiscard]] const float* Lifetime() const noexcept { return lifetime_.data(); }
  [[nodiscard]] const float* StartSize() const noexcept { return startSize_.data(); }
  [[nodiscard]] const float* EndSize() const noexcept { return endSize_.data(); }
  [[nodiscard]] const std::uint8_t* StartR() const noexcept { return startR_.data(); }
  [[nodiscard]] const std::uint8_t* StartG() const noexcept { return startG_.data(); }
  [[nodiscard]] const std::uint8_t* StartB() const noexcept { return startB_.data(); }
  [[nodiscard]] const std::uint8_t* StartAlpha() const noexcept { return startAlpha_.data(); }
  [[nodiscard]] const std::uint8_t* EndR() const noexcept { return endR_.data(); }
  [[nodiscard]] const std::uint8_t* EndG() const noexcept { return endG_.data(); }
  [[nodiscard]] const std::uint8_t* EndB() const noexcept { return endB_.data(); }
  [[nodiscard]] const std::uint8_t* EndAlpha() const noexcept { return endAlpha_.data(); }
  [[nodiscard]] const float* Rotation() const noexcept { return rotation_.data(); }
  [[nodiscard]] const std::uint32_t* TextureId() const noexcept { return textureId_.data(); }
  [[nodiscard]] const int* Layer() const noexcept { return layer_.data(); }
  [[nodiscard]] const std::uint8_t* BlendMode() const noexcept { return blendMode_.data(); }
  [[nodiscard]] const std::uint8_t* MaterialId() const noexcept { return materialId_.data(); }
  [[nodiscard]] const std::uint8_t* IsFixed() const noexcept { return isFixed_.data(); }

  static ParticlePool& Ensure(Registry& registry, std::uint32_t defaultCapacity = kDefaultCapacity);

 private:
  [[nodiscard]] std::uint32_t NextRandomU32() noexcept;
  [[nodiscard]] float NextFloat01() noexcept;
  [[nodiscard]] float NextRange(float lo, float hi) noexcept;
  void CopySlot(std::uint32_t src, std::uint32_t dst) noexcept;

  std::uint32_t capacity_ = 0;
  std::uint32_t activeCount_ = 0;
  std::uint32_t rngState_ = 0x9E3779B9u;

  std::vector<float> x_;
  std::vector<float> y_;
  std::vector<float> vx_;
  std::vector<float> vy_;
  std::vector<float> gravityX_;
  std::vector<float> gravityY_;
  std::vector<float> drag_;
  std::vector<float> age_;
  std::vector<float> lifetime_;
  std::vector<float> startSize_;
  std::vector<float> endSize_;
  std::vector<std::uint8_t> startR_;
  std::vector<std::uint8_t> startG_;
  std::vector<std::uint8_t> startB_;
  std::vector<std::uint8_t> startAlpha_;
  std::vector<std::uint8_t> endR_;
  std::vector<std::uint8_t> endG_;
  std::vector<std::uint8_t> endB_;
  std::vector<std::uint8_t> endAlpha_;
  std::vector<float> rotation_;
  std::vector<float> angularVel_;
  std::vector<std::uint32_t> textureId_;
  std::vector<int> layer_;
  std::vector<std::uint8_t> blendMode_;
  std::vector<std::uint8_t> materialId_;
  std::vector<std::uint8_t> isFixed_;
  std::vector<std::uint64_t> ownerEntity_;

  std::array<TextureSlot, kMaxTextures> textures_{};
  std::uint32_t textureCount_ = 0;
  std::uint64_t lastTextureGeneration_ = 0;
};

// Presentation-phase bulk system that drains ParticleEmitterComponent bursts/rates into
// ParticlePool and steps the SoA particle simulation.
class ParticleSimulationSystem {
 public:
  void operator()(const ContextFacade& context);

 private:
  std::unique_ptr<ComponentQuery<ParticleEmitterComponent>> emitterQuery_;
};
