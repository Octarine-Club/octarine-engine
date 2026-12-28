#pragma once

#include <SDL3/SDL_pixels.h>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "Systems/Particles/ParticleTypes.h"

namespace octarine::particles {

inline constexpr std::uint32_t kLutSampleCount = 65U;
inline constexpr std::uint32_t kLutLastIndex = 63U;
inline constexpr std::uint32_t kMaxLayersPerEffect = 8U;
inline constexpr std::uint32_t kMaxFlipbookFrames = 64U;

// Bitmask computed on bake to dispatch Pass 1 integration loops without per-particle branching.
struct LayerFeatureMask {
  static constexpr std::uint32_t kNone = 0U;
  static constexpr std::uint32_t kDrag = 1U << 0U;
  static constexpr std::uint32_t kGravity = 1U << 1U;
  static constexpr std::uint32_t kRotation = 1U << 2U;
  static constexpr std::uint32_t kSpeedCurve = 1U << 3U;
  static constexpr std::uint32_t kRotCurve = 1U << 4U;
  static constexpr std::uint32_t kAttractors = 1U << 5U;
  static constexpr std::uint32_t kHeight25D = 1U << 6U;
};

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)  // Structure padded due to alignas(64) cache-line alignment.
#endif

// 65-sample baked float lookup table (64 intervals + guard element samples[64] == samples[63]).
struct alignas(64) BakedFloatLut {
  float samples[kLutSampleCount]{};
  CurveInterp interp = CurveInterp::Linear;

  constexpr void FillConstant(const float value) noexcept {
    for (float& sample : samples) {
      sample = value;
    }
  }

  [[nodiscard]] inline float Sample(const float t) const noexcept {
    // Inverted comparisons map NaN into the 0.0F branch so idx stays strictly in [0, kLutLastIndex].
    const float clamped = (t > 0.0F) ? ((t < 1.0F) ? t : 1.0F) : 0.0F;
    const float scaled = clamped * static_cast<float>(kLutLastIndex);
    const auto idx = static_cast<std::uint32_t>(scaled);
    const float frac = scaled - static_cast<float>(idx);
    const float weight = (interp == CurveInterp::Step) ? 0.0F : frac;
    return samples[idx] + ((samples[idx + 1U] - samples[idx]) * weight);
  }
};
static_assert(alignof(BakedFloatLut) == 64U);
static_assert(std::is_trivially_copyable_v<BakedFloatLut>);

// 65-sample baked RGBA color lookup table (guard element samples[64] == samples[63]).
struct alignas(64) BakedColorLut {
  SDL_FColor samples[kLutSampleCount]{};
  CurveInterp interp = CurveInterp::Linear;

  constexpr void FillConstant(const SDL_FColor color) noexcept {
    for (SDL_FColor& sample : samples) {
      sample = color;
    }
  }

  [[nodiscard]] inline SDL_FColor Sample(const float t) const noexcept {
    // Inverted comparisons map NaN into the 0.0F branch so idx stays strictly in [0, kLutLastIndex].
    const float clamped = (t > 0.0F) ? ((t < 1.0F) ? t : 1.0F) : 0.0F;
    const float scaled = clamped * static_cast<float>(kLutLastIndex);
    const auto idx = static_cast<std::uint32_t>(scaled);
    const float frac = scaled - static_cast<float>(idx);
    const float weight = (interp == CurveInterp::Step) ? 0.0F : frac;
    const SDL_FColor& a = samples[idx];
    const SDL_FColor& b = samples[idx + 1U];
    return SDL_FColor{
        a.r + ((b.r - a.r) * weight),
        a.g + ((b.g - a.g) * weight),
        a.b + ((b.b - a.b) * weight),
        a.a + ((b.a - a.a) * weight),
    };
  }
};
static_assert(alignof(BakedColorLut) == 64U);
static_assert(std::is_trivially_copyable_v<BakedColorLut>);

// Strictly hot runtime layer definition. Contains zero std::vector or std::string fields;
// editable curves, names, asset paths, and comments live in parallel cold EffectAuthoringData.
struct EmitterLayerDef {
  BakedFloatLut sizeLut{};
  BakedFloatLut speedLut{};
  BakedFloatLut rotLut{};
  BakedColorLut colorLut{};
  std::array<UvRect, kMaxFlipbookFrames> uvFrames{};

  FloatRange lifetime{0.5F, 1.0F};
  FloatRange speed{0.0F, 0.0F};
  FloatRange angleRad{0.0F, 6.2831853F};
  FloatRange initialRot{0.0F, 0.0F};
  FloatRange angVel{0.0F, 0.0F};
  FloatRange initialZ{0.0F, 0.0F};
  FloatRange initialVz{0.0F, 0.0F};
  FloatRange size{4.0F, 4.0F};
  ReducedFlashPolicy reducedFlash{};

  float emissionRate = 0.0F;
  float startDelay = 0.0F;
  float duration = 0.0F;

  float shapeRadius = 0.0F;
  float shapeInnerRadius = 0.0F;
  float shapeWidth = 0.0F;
  float shapeHeight = 0.0F;
  float shapeAngleSpread = 0.5235988F;

  float gravityX = 0.0F;
  float gravityY = 0.0F;
  float drag = 0.0F;

  float gravityZ = -500.0F;
  float restitution = 0.45F;
  float groundFriction = 0.8F;
  float zScale = 1.0F;
  float shadowAlpha = 0.35F;
  float shadowScale = 1.0F;

  float aspectRatio = 1.0F;
  float stretchScale = 0.03F;
  float minStretch = 1.0F;
  float maxStretch = 16.0F;
  float shaderSpeedRef = 200.0F;
  float flipbookFps = 0.0F;

  std::uint32_t burstCount = 0U;
  std::uint32_t maxParticles = 0U;
  std::uint32_t attractorMask = 0U;
  std::int32_t layer = 0;
  std::int32_t shadowLayer = -1;
  std::uint32_t textureSlot = 0U;
  std::uint32_t featureMask = LayerFeatureMask::kNone;

  std::uint16_t uvFrameCount = 0U;
  std::uint8_t flipbookCols = 1U;
  std::uint8_t flipbookRows = 1U;
  std::uint8_t materialId = 0U;
  std::uint8_t qualityMinTier = 0U;

  EmitShapeType shapeType = EmitShapeType::Point;
  ParticleRenderMode renderMode = ParticleRenderMode::Quad;
  BlendMode blendMode = BlendMode::Blend;
  VertexColorMode vertexColorMode = VertexColorMode::Rgba;

  bool emitOutward = true;
  bool alignToVelocity = false;
  bool hasHeight = false;
  bool drawShadow = false;
  bool flipbookLoop = true;
  bool flipbookRandomStart = false;
  bool isFixed = false;
  bool snapToPixel = false;
  bool looping = true;
  bool enabled = true;
  bool mutedByAuthoring = false;

  [[nodiscard]] constexpr bool IsActive() const noexcept { return enabled && !mutedByAuthoring; }
  [[nodiscard]] static EmitterLayerDef MakeDefault() noexcept;
};
static_assert(std::is_trivially_copyable_v<EmitterLayerDef>);

// Strictly hot runtime effect definition (up to 8 layers, zero heap allocations).
struct ParticleEffectDef {
  std::array<EmitterLayerDef, kMaxLayersPerEffect> layers{};
  std::uint32_t layerCount = 0U;
  std::uint32_t generation = 1U;
  EmitterClock clock = EmitterClock::Sim;
  bool sceneScoped = false;
  bool valid = false;
  std::uint8_t pad = 0U;

  [[nodiscard]] static ParticleEffectDef MakeDefault() noexcept;
};
static_assert(std::is_trivially_copyable_v<ParticleEffectDef>);

#ifdef _MSC_VER
#pragma warning(pop)
#endif

// Cold authoring structures stored in ParticleEffectRegistry::authoringSlots_ (never on hot paths).
struct FloatKeyframe {
  float t = 0.0F;
  float value = 1.0F;
};

struct ColorKeyframe {
  float t = 0.0F;
  SDL_FColor color{1.0F, 1.0F, 1.0F, 1.0F};
};

struct LayerAuthoringData {
  std::string name{};
  std::string textureAssetId{};
  std::string materialName{};
  std::vector<FloatKeyframe> sizeCurve{};
  std::vector<FloatKeyframe> speedCurve{};
  std::vector<FloatKeyframe> rotCurve{};
  std::vector<ColorKeyframe> colorGradient{};
  CurveInterp sizeInterp = CurveInterp::Linear;
  CurveInterp speedInterp = CurveInterp::Linear;
  CurveInterp rotInterp = CurveInterp::Linear;
  CurveInterp colorInterp = CurveInterp::Linear;
  bool solo = false;
  bool mute = false;
};

struct EffectAuthoringData {
  std::string name{};
  std::string sourcePath{};
  std::vector<LayerAuthoringData> layers{};
  bool dirty = false;
};

// Stores hot ParticleEffectDef entries densely by EffectId and parallel cold EffectAuthoringData
// in authoringSlots_ so simulation and rendering never touch authoring vectors or strings.
class ParticleEffectRegistry {
 public:
  ParticleEffectRegistry();

  // Reserves or returns the stable EffectId for `name`. Newly interned slots start invalid until
  // populated by UpsertEffect.
  EffectId InternEffect(std::string_view name);

  // Inserts or updates `name` in-place while preserving EffectId and active particles, bumping
  // the effect generation and baking all 65-sample LUTs and feature masks.
  EffectId UpsertEffect(std::string_view name, const ParticleEffectDef& hotDef,
                        const EffectAuthoringData& coldAuthoring);
  EffectId UpsertEffect(std::string_view name, const ParticleEffectDef& hotDef);

  [[nodiscard]] EffectId FindEffect(std::string_view name) const noexcept;
  [[nodiscard]] const ParticleEffectDef* GetEffect(EffectId id) const noexcept;
  [[nodiscard]] ParticleEffectDef* GetEffectMutable(EffectId id) noexcept;
  [[nodiscard]] const EffectAuthoringData* GetAuthoring(EffectId id) const noexcept;
  [[nodiscard]] EffectAuthoringData* GetAuthoringMutable(EffectId id) noexcept;

  // Bakes all curves/gradients from authoringSlots_[id] into effects_[id] and updates featureMask.
  void BakeLuts(EffectId id) noexcept;

  // Returns total number of interned effect slots (excluding invalid sentinel slot 0).
  [[nodiscard]] std::uint32_t EffectCount() const noexcept;
  [[nodiscard]] std::string_view EffectName(EffectId id) const noexcept;

  // Invalidates all effects marked sceneScoped while preserving persistent effects and stable IDs.
  void ClearSceneScoped() noexcept;

  [[nodiscard]] std::uint64_t DefinitionGeneration() const noexcept { return definitionGeneration_; }
  void BumpDefinitionGeneration() noexcept { ++definitionGeneration_; }

  static void BakeFloatLut(const std::vector<FloatKeyframe>& keys, CurveInterp interp, BakedFloatLut& out,
                           float defaultValue = 1.0F) noexcept;
  static void BakeColorLut(const std::vector<ColorKeyframe>& keys, CurveInterp interp, BakedColorLut& out) noexcept;
  static void RebuildFlipbookUvs(EmitterLayerDef& layer, UvRect baseRect) noexcept;
  [[nodiscard]] static std::uint32_t ComputeLayerFeatureMask(const EmitterLayerDef& layer) noexcept;

 private:
  struct StringHash {
    using is_transparent = void;
    std::size_t operator()(const std::string_view sv) const noexcept { return std::hash<std::string_view>{}(sv); }
    std::size_t operator()(const std::string& s) const noexcept { return std::hash<std::string_view>{}(s); }
  };

  // Hot array indexed by EffectId::value (slot 0 is invalid sentinel).
  std::vector<ParticleEffectDef> effects_{};
  // Parallel cold array indexed by the exact same EffectId::value.
  std::vector<EffectAuthoringData> authoringSlots_{};
  std::unordered_map<std::string, EffectId, StringHash, std::equal_to<>> nameToId_{};
  std::uint64_t definitionGeneration_ = 1ULL;
};

}  // namespace octarine::particles
