#pragma once

#include <cstdint>
#include <type_traits>

namespace octarine::particles {

// Dense 1-based identifier into ParticleEffectRegistry (0 = invalid).
struct EffectId {
  std::uint32_t value{0U};

  [[nodiscard]] constexpr bool IsValid() const noexcept { return value != 0U; }
  constexpr explicit operator bool() const noexcept { return IsValid(); }
  constexpr bool operator==(const EffectId&) const noexcept = default;
};
static_assert(sizeof(EffectId) == 4U);
static_assert(std::is_standard_layout_v<EffectId>);
static_assert(std::is_trivially_copyable_v<EffectId>);

// 64-bit generational handle into ParticleWorld::EmitterPool (0 = invalid).
// High 32 bits store generation (always >= 1 for valid handles); low 32 bits store slot index.
struct ParticleHandle {
  std::uint64_t value{0ULL};

  [[nodiscard]] constexpr bool IsValid() const noexcept { return value != 0ULL; }
  [[nodiscard]] constexpr std::uint32_t SlotIndex() const noexcept {
    return static_cast<std::uint32_t>(value & 0xFFFFFFFFULL);
  }
  [[nodiscard]] constexpr std::uint32_t Generation() const noexcept { return static_cast<std::uint32_t>(value >> 32U); }
  [[nodiscard]] static constexpr ParticleHandle Make(const std::uint32_t slot,
                                                     const std::uint32_t generation) noexcept {
    return ParticleHandle{(static_cast<std::uint64_t>(generation) << 32U) | static_cast<std::uint64_t>(slot)};
  }

  constexpr explicit operator bool() const noexcept { return IsValid(); }
  constexpr bool operator==(const ParticleHandle&) const noexcept = default;
};
static_assert(sizeof(ParticleHandle) == 8U);
static_assert(std::is_standard_layout_v<ParticleHandle>);
static_assert(std::is_trivially_copyable_v<ParticleHandle>);

// 24-byte POD ECS component attaching a ParticleWorld v2 emitter to an entity.
// Zero std::string, zero heap allocations; synced from GlobalTransformComponent / PositionComponent.
struct ParticleEmitterAttachment {
  static constexpr std::uint8_t kFlagAutoPlay = 0x01U;
  static constexpr std::uint8_t kFlagStopOnDestroy = 0x02U;
  static constexpr std::uint8_t kFlagEnabled = 0x04U;
  static constexpr std::uint8_t kDefaultFlags = kFlagAutoPlay | kFlagEnabled;

  ParticleHandle handle{};  // 8 B (64-bit generational handle, 0 until spawned)
  EffectId effectId{};      // 4 B
  float offsetX = 0.0F;     // 4 B
  float offsetY = 0.0F;     // 4 B
  std::uint8_t flags = kDefaultFlags;
  std::uint8_t pad[3]{};

  [[nodiscard]] constexpr bool AutoPlay() const noexcept { return (flags & kFlagAutoPlay) != 0U; }
  [[nodiscard]] constexpr bool StopOnDestroy() const noexcept { return (flags & kFlagStopOnDestroy) != 0U; }
  [[nodiscard]] constexpr bool Enabled() const noexcept { return (flags & kFlagEnabled) != 0U; }

  constexpr void SetAutoPlay(const bool value) noexcept {
    flags =
        value ? static_cast<std::uint8_t>(static_cast<unsigned int>(flags) | static_cast<unsigned int>(kFlagAutoPlay))
              : static_cast<std::uint8_t>(static_cast<unsigned int>(flags) & ~static_cast<unsigned int>(kFlagAutoPlay));
  }
  constexpr void SetStopOnDestroy(const bool value) noexcept {
    flags = value ? static_cast<std::uint8_t>(static_cast<unsigned int>(flags) |
                                              static_cast<unsigned int>(kFlagStopOnDestroy))
                  : static_cast<std::uint8_t>(static_cast<unsigned int>(flags) &
                                              ~static_cast<unsigned int>(kFlagStopOnDestroy));
  }
  constexpr void SetEnabled(const bool value) noexcept {
    flags =
        value ? static_cast<std::uint8_t>(static_cast<unsigned int>(flags) | static_cast<unsigned int>(kFlagEnabled))
              : static_cast<std::uint8_t>(static_cast<unsigned int>(flags) & ~static_cast<unsigned int>(kFlagEnabled));
  }
};

static_assert(sizeof(ParticleEmitterAttachment) == 24U);
static_assert(std::is_standard_layout_v<ParticleEmitterAttachment>);
static_assert(std::is_trivially_copyable_v<ParticleEmitterAttachment>);

}  // namespace octarine::particles
