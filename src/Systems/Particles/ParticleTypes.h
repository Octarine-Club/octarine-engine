#pragma once

#include <SDL3/SDL_pixels.h>

#include <cstdint>
#include <string_view>
#include <type_traits>

#include "Components/ParticleEmitterAttachment.h"
#include "General/BlendMode.h"

namespace octarine::particles {

// 64-bit generational handle into ParticleWorld::AttractorPool (0 = invalid).
struct AttractorHandle {
  std::uint64_t value{0ULL};

  [[nodiscard]] constexpr bool IsValid() const noexcept { return value != 0ULL; }
  [[nodiscard]] constexpr std::uint32_t SlotIndex() const noexcept {
    return static_cast<std::uint32_t>(value & 0xFFFFFFFFULL);
  }
  [[nodiscard]] constexpr std::uint32_t Generation() const noexcept { return static_cast<std::uint32_t>(value >> 32U); }
  [[nodiscard]] static constexpr AttractorHandle Make(const std::uint32_t slot,
                                                      const std::uint32_t generation) noexcept {
    return AttractorHandle{(static_cast<std::uint64_t>(generation) << 32U) | static_cast<std::uint64_t>(slot)};
  }

  constexpr explicit operator bool() const noexcept { return IsValid(); }
  constexpr bool operator==(const AttractorHandle&) const noexcept = default;
};
static_assert(sizeof(AttractorHandle) == 8U);
static_assert(std::is_standard_layout_v<AttractorHandle>);
static_assert(std::is_trivially_copyable_v<AttractorHandle>);

// Selects which delta-time clock advances an effect's emitters and live particles.
// - Sim: advances smoothly at native display refresh (120/144Hz-safe via FrameTimingState::simClockDt),
//   scales with timeScale, and freezes immediately on hitstop or ECS pause.
// - Unscaled: advances by clampedFrameDt regardless of timeScale or gameplay pause (UI/menu VFX).
enum class EmitterClock : std::uint8_t {
  Sim = 0U,
  Unscaled = 1U,
};

enum class EmitShapeType : std::uint8_t {
  Point = 0U,
  Circle = 1U,
  Ring = 2U,
  Box = 3U,
  Line = 4U,
  Cone = 5U,
};

enum class ParticleRenderMode : std::uint8_t {
  Quad = 0U,
  Sprite = 1U,
  Stretched = 2U,
  Ring = 3U,
};

enum class VertexColorMode : std::uint8_t {
  Rgba = 0U,
  ShaderData = 1U,
};

enum class CurveInterp : std::uint8_t {
  Linear = 0U,
  Step = 1U,
};

[[nodiscard]] constexpr const char* ToString(const EmitterClock clock) noexcept {
  return (clock == EmitterClock::Unscaled) ? "unscaled" : "sim";
}

[[nodiscard]] constexpr EmitterClock EmitterClockFromString(const std::string_view name,
                                                            const EmitterClock fallback = EmitterClock::Sim) noexcept {
  if (name == "sim") return EmitterClock::Sim;
  if (name == "unscaled") return EmitterClock::Unscaled;
  return fallback;
}

[[nodiscard]] constexpr const char* ToString(const EmitShapeType shape) noexcept {
  switch (shape) {
    case EmitShapeType::Circle:
      return "circle";
    case EmitShapeType::Ring:
      return "ring";
    case EmitShapeType::Box:
      return "box";
    case EmitShapeType::Line:
      return "line";
    case EmitShapeType::Cone:
      return "cone";
    case EmitShapeType::Point:
    default:
      return "point";
  }
}

[[nodiscard]] constexpr EmitShapeType EmitShapeTypeFromString(
    const std::string_view name, const EmitShapeType fallback = EmitShapeType::Point) noexcept {
  if (name == "point") return EmitShapeType::Point;
  if (name == "circle") return EmitShapeType::Circle;
  if (name == "ring") return EmitShapeType::Ring;
  if (name == "box") return EmitShapeType::Box;
  if (name == "line") return EmitShapeType::Line;
  if (name == "cone") return EmitShapeType::Cone;
  return fallback;
}

[[nodiscard]] constexpr const char* ToString(const ParticleRenderMode mode) noexcept {
  switch (mode) {
    case ParticleRenderMode::Sprite:
      return "sprite";
    case ParticleRenderMode::Stretched:
      return "stretched";
    case ParticleRenderMode::Ring:
      return "ring";
    case ParticleRenderMode::Quad:
    default:
      return "quad";
  }
}

[[nodiscard]] constexpr ParticleRenderMode ParticleRenderModeFromString(
    const std::string_view name, const ParticleRenderMode fallback = ParticleRenderMode::Quad) noexcept {
  if (name == "quad") return ParticleRenderMode::Quad;
  if (name == "sprite") return ParticleRenderMode::Sprite;
  if (name == "stretched") return ParticleRenderMode::Stretched;
  if (name == "ring") return ParticleRenderMode::Ring;
  return fallback;
}

[[nodiscard]] constexpr const char* ToString(const VertexColorMode mode) noexcept {
  return (mode == VertexColorMode::ShaderData) ? "shader_data" : "rgba";
}

[[nodiscard]] constexpr VertexColorMode VertexColorModeFromString(
    const std::string_view name, const VertexColorMode fallback = VertexColorMode::Rgba) noexcept {
  if (name == "rgba") return VertexColorMode::Rgba;
  if (name == "shader_data") return VertexColorMode::ShaderData;
  return fallback;
}

[[nodiscard]] constexpr const char* ToString(const CurveInterp interp) noexcept {
  return (interp == CurveInterp::Step) ? "step" : "linear";
}

[[nodiscard]] constexpr CurveInterp CurveInterpFromString(const std::string_view name,
                                                          const CurveInterp fallback = CurveInterp::Linear) noexcept {
  if (name == "linear") return CurveInterp::Linear;
  if (name == "step") return CurveInterp::Step;
  return fallback;
}

struct FloatRange {
  float min = 0.0F;
  float max = 0.0F;
};

struct UvRect {
  float u0 = 0.0F;
  float v0 = 0.0F;
  float u1 = 1.0F;
  float v1 = 1.0F;
};

// POD burst request usable directly from native C++ game modules and parallel worker threads.
struct BurstParams {
  SDL_FColor tint{1.0F, 1.0F, 1.0F, 1.0F};
  float x = 0.0F;
  float y = 0.0F;
  float angleRad = 0.0F;
  float countScale = 1.0F;
  float scale = 1.0F;
  float speedScale = 1.0F;
  float radiusOverride = -1.0F;  // < 0 uses layer's authored shape radius
  std::int32_t layerOverride = -1;
  std::uint32_t explicitCount = 0U;  // 0 uses layer burstCount * countScale
  std::uint8_t clipId = 0U;
  std::int8_t fixedOverride = -1;  // -1 = layer default, 0 = world-space, 1 = screen-fixed
  std::uint8_t pad[2]{};
};
static_assert(std::is_trivially_copyable_v<BurstParams>);

// POD spawn parameters for continuous or timed emitters managed in EmitterPool.
struct SpawnParams {
  SDL_FColor tint{1.0F, 1.0F, 1.0F, 1.0F};
  std::uint64_t ownerEntityId = ~0ULL;
  float x = 0.0F;
  float y = 0.0F;
  float offsetX = 0.0F;
  float offsetY = 0.0F;
  float rotation = 0.0F;
  float scale = 1.0F;
  float rateScale = 1.0F;
  float intensity = 1.0F;
  float durationOverride = -1.0F;  // < 0 uses layer default, 0 = infinite
  float radiusOverride = -1.0F;
  std::int32_t layerOverride = -1;
  std::uint8_t clipId = 0U;
  std::int8_t fixedOverride = -1;
  bool autoBurst = true;
  bool paused = false;
  bool studioPreview = false;
  std::uint8_t pad[3]{};
};
static_assert(std::is_trivially_copyable_v<SpawnParams>);

// Descriptor for adding or updating a point/vortex attractor in ParticleWorld::AttractorPool.
struct AttractorDesc {
  float x = 0.0F;
  float y = 0.0F;
  float strength = 0.0F;         // Positive pulls toward (x, y); negative repels
  float radius = 200.0F;         // Linear falloff radius; <= 0 means infinite range
  float tangentStrength = 0.0F;  // Tangential swirl acceleration perpendicular to radial axis
  float killRadius = 0.0F;       // Particles arriving within killRadius are killed on contact
  std::uint32_t channelMask = 0xFFFFFFFFU;
  bool enabled = true;
  std::uint8_t pad[3]{};
};
static_assert(std::is_trivially_copyable_v<AttractorDesc>);

// Inline per-layer accessibility overrides active when ParticleWorld::ReducedFlash() is enabled.
struct ReducedFlashPolicy {
  float countScale = 1.0F;
  float alphaScale = 1.0F;
  float sizeScale = 1.0F;
  BlendMode blendOverride = BlendMode::Blend;
  bool hasBlendOverride = false;
  bool disableLayer = false;
  std::uint8_t pad[1]{};
};
static_assert(std::is_trivially_copyable_v<ReducedFlashPolicy>);

// Optional custom visibility culling predicate invoked during rendering.
// CONTRACT: Implementations MUST be strictly read-only, lock-free, and safe to invoke
// concurrently from worker threads (for example reading a pre-built fog-of-war spatial bitset).
using ParticleVisibilityFn = bool (*)(void* userData, float worldX, float worldY, int layer) noexcept;

}  // namespace octarine::particles
