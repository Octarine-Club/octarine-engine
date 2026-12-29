#include "Systems/Particles/ParticleEffectDef.h"

#include <algorithm>
#include <cmath>

namespace octarine::particles {

namespace {

constexpr float kEpsilon = 1e-5F;

[[nodiscard]] bool IsNonUniformFloatLut(const BakedFloatLut& lut, const float identityValue) noexcept {
  return std::ranges::any_of(lut.samples, [identityValue](const float sample) noexcept {
    return std::abs(sample - identityValue) > kEpsilon;
  });
}

[[nodiscard]] float EvaluateFloatKeyframes(const std::vector<FloatKeyframe>& keys, const CurveInterp interp,
                                           const float t) noexcept {
  if (keys.empty()) {
    return 1.0F;
  }
  if (keys.size() == 1U || t <= keys.front().t) {
    return keys.front().value;
  }
  if (t >= keys.back().t) {
    return keys.back().value;
  }
  for (std::size_t i = 0U; i + 1U < keys.size(); ++i) {
    const FloatKeyframe& a = keys[i];
    const FloatKeyframe& b = keys[i + 1U];
    if (t <= b.t) {
      if (interp == CurveInterp::Step) {
        return a.value;
      }
      const double span = static_cast<double>(b.t) - static_cast<double>(a.t);
      if (span <= static_cast<double>(kEpsilon)) {
        return b.value;
      }
      const float frac =
          static_cast<float>(std::clamp((static_cast<double>(t) - static_cast<double>(a.t)) / span, 0.0, 1.0));
      return a.value + ((b.value - a.value) * frac);
    }
  }
  return keys.back().value;
}

[[nodiscard]] SDL_FColor EvaluateColorKeyframes(const std::vector<ColorKeyframe>& keys, const CurveInterp interp,
                                                const float t) noexcept {
  constexpr SDL_FColor kWhite{1.0F, 1.0F, 1.0F, 1.0F};
  if (keys.empty()) {
    return kWhite;
  }
  if (keys.size() == 1U || t <= keys.front().t) {
    return keys.front().color;
  }
  if (t >= keys.back().t) {
    return keys.back().color;
  }
  for (std::size_t i = 0U; i + 1U < keys.size(); ++i) {
    const ColorKeyframe& a = keys[i];
    const ColorKeyframe& b = keys[i + 1U];
    if (t <= b.t) {
      if (interp == CurveInterp::Step) {
        return a.color;
      }
      const double span = static_cast<double>(b.t) - static_cast<double>(a.t);
      if (span <= static_cast<double>(kEpsilon)) {
        return b.color;
      }
      const float frac =
          static_cast<float>(std::clamp((static_cast<double>(t) - static_cast<double>(a.t)) / span, 0.0, 1.0));
      return SDL_FColor{
          a.color.r + ((b.color.r - a.color.r) * frac),
          a.color.g + ((b.color.g - a.color.g) * frac),
          a.color.b + ((b.color.b - a.color.b) * frac),
          a.color.a + ((b.color.a - a.color.a) * frac),
      };
    }
  }
  return keys.back().color;
}

void SanitizeLayerBounds(EmitterLayerDef& layer) noexcept {
  if (layer.maxStretch < layer.minStretch) {
    layer.maxStretch = layer.minStretch;
  }
  if (layer.uvFrameCount > kMaxFlipbookFrames) {
    layer.uvFrameCount = static_cast<std::uint16_t>(kMaxFlipbookFrames);
  }
  layer.sizeLut.samples[kLutSampleCount - 1U] = layer.sizeLut.samples[kLutLastIndex];
  layer.speedLut.samples[kLutSampleCount - 1U] = layer.speedLut.samples[kLutLastIndex];
  layer.rotLut.samples[kLutSampleCount - 1U] = layer.rotLut.samples[kLutLastIndex];
  layer.colorLut.samples[kLutSampleCount - 1U] = layer.colorLut.samples[kLutLastIndex];
  if (layer.uvFrameCount == 0U) {
    ParticleEffectRegistry::RebuildFlipbookUvs(layer, UvRect{0.0F, 0.0F, 1.0F, 1.0F});
  }
  layer.featureMask = ParticleEffectRegistry::ComputeLayerFeatureMask(layer);
}

void BakeSingleLayer(EmitterLayerDef& layer, const LayerAuthoringData* la) noexcept {
  if (la != nullptr) {
    ParticleEffectRegistry::BakeFloatLut(la->sizeCurve, la->sizeInterp, layer.sizeLut, 1.0F);
    ParticleEffectRegistry::BakeFloatLut(la->speedCurve, la->speedInterp, layer.speedLut, 1.0F);
    ParticleEffectRegistry::BakeFloatLut(la->rotCurve, la->rotInterp, layer.rotLut, 1.0F);
    ParticleEffectRegistry::BakeColorLut(la->colorGradient, la->colorInterp, layer.colorLut);
  }
  SanitizeLayerBounds(layer);
}

void ApplyLayerSoloMute(ParticleEffectDef& effect, const EffectAuthoringData& auth) noexcept {
  bool anySolo = false;
  for (std::size_t i = 0U; i < effect.layerCount && i < auth.layers.size(); ++i) {
    if (auth.layers[i].solo) {
      anySolo = true;
      break;
    }
  }
  for (std::uint32_t i = 0U; i < effect.layerCount; ++i) {
    if (i < auth.layers.size()) {
      const LayerAuthoringData& la = auth.layers[i];
      effect.layers[i].mutedByAuthoring = la.mute || (anySolo && !la.solo);
    } else {
      effect.layers[i].mutedByAuthoring = anySolo;
    }
  }
}

}  // namespace

EmitterLayerDef EmitterLayerDef::MakeDefault() noexcept {
  EmitterLayerDef layer{};
  layer.sizeLut.FillConstant(1.0F);
  layer.speedLut.FillConstant(1.0F);
  layer.rotLut.FillConstant(1.0F);
  layer.colorLut.FillConstant(SDL_FColor{1.0F, 1.0F, 1.0F, 1.0F});
  layer.uvFrames[0] = UvRect{0.0F, 0.0F, 1.0F, 1.0F};
  layer.uvFrameCount = 1U;
  return layer;
}

ParticleEffectDef ParticleEffectDef::MakeDefault() noexcept {
  ParticleEffectDef def{};
  for (EmitterLayerDef& layer : def.layers) {
    layer = EmitterLayerDef::MakeDefault();
  }
  def.layerCount = 0U;
  def.generation = 1U;
  def.clock = EmitterClock::Sim;
  def.sceneScoped = false;
  def.valid = false;
  return def;
}

ParticleEffectRegistry::ParticleEffectRegistry() {
  effects_.push_back(ParticleEffectDef::MakeDefault());
  authoringSlots_.emplace_back();
}

EffectId ParticleEffectRegistry::InternEffect(const std::string_view name) {
  if (name.empty()) {
    return EffectId{};
  }
  if (const auto it = nameToId_.find(name); it != nameToId_.end()) {
    return it->second;
  }
  const auto nextId = static_cast<std::uint32_t>(effects_.size());
  effects_.push_back(ParticleEffectDef::MakeDefault());
  EffectAuthoringData auth{};
  auth.name = std::string(name);
  authoringSlots_.push_back(std::move(auth));
  const EffectId id{nextId};
  nameToId_.emplace(std::string(name), id);
  return id;
}

EffectId ParticleEffectRegistry::UpsertEffect(const std::string_view name, const ParticleEffectDef& hotDef,
                                              const EffectAuthoringData& coldAuthoring) {
  const EffectId id = InternEffect(name);
  if (!id.IsValid()) {
    return id;
  }

  ParticleEffectDef& dstHot = effects_[id.value];
  const std::uint32_t nextGen = dstHot.generation + 1U;
  dstHot = hotDef;
  dstHot.layerCount = std::min(hotDef.layerCount, kMaxLayersPerEffect);
  dstHot.generation = (nextGen == 0U) ? 1U : nextGen;
  dstHot.valid = true;

  EffectAuthoringData& dstCold = authoringSlots_[id.value];
  dstCold = coldAuthoring;
  dstCold.name = std::string(name);
  if (dstCold.layers.size() < dstHot.layerCount) {
    dstCold.layers.resize(dstHot.layerCount);
  }

  BakeLuts(id);
  ++definitionGeneration_;
  return id;
}

EffectId ParticleEffectRegistry::UpsertEffect(const std::string_view name, const ParticleEffectDef& hotDef) {
  const EffectId id = InternEffect(name);
  if (!id.IsValid()) {
    return id;
  }

  ParticleEffectDef& dstHot = effects_[id.value];
  const std::uint32_t nextGen = dstHot.generation + 1U;
  dstHot = hotDef;
  dstHot.layerCount = std::min(hotDef.layerCount, kMaxLayersPerEffect);
  dstHot.generation = (nextGen == 0U) ? 1U : nextGen;
  dstHot.valid = true;

  EffectAuthoringData& dstCold = authoringSlots_[id.value];
  dstCold.name = std::string(name);
  dstCold.layers.resize(dstHot.layerCount);

  for (std::uint32_t i = 0U; i < dstHot.layerCount; ++i) {
    dstHot.layers[i].mutedByAuthoring = false;
    SanitizeLayerBounds(dstHot.layers[i]);
  }
  ++definitionGeneration_;
  return id;
}

EffectId ParticleEffectRegistry::FindEffect(const std::string_view name) const noexcept {
  if (name.empty()) {
    return EffectId{};
  }
  const auto it = nameToId_.find(name);
  return (it != nameToId_.end()) ? it->second : EffectId{};
}

const ParticleEffectDef* ParticleEffectRegistry::GetEffect(const EffectId id) const noexcept {
  if (!id.IsValid() || id.value >= effects_.size()) {
    return nullptr;
  }
  return effects_[id.value].valid ? &effects_[id.value] : nullptr;
}

ParticleEffectDef* ParticleEffectRegistry::GetEffectMutable(const EffectId id) noexcept {
  if (!id.IsValid() || id.value >= effects_.size()) {
    return nullptr;
  }
  return effects_[id.value].valid ? &effects_[id.value] : nullptr;
}

const EffectAuthoringData* ParticleEffectRegistry::GetAuthoring(const EffectId id) const noexcept {
  if (!id.IsValid() || id.value >= authoringSlots_.size()) {
    return nullptr;
  }
  return &authoringSlots_[id.value];
}

EffectAuthoringData* ParticleEffectRegistry::GetAuthoringMutable(const EffectId id) noexcept {
  if (!id.IsValid() || id.value >= authoringSlots_.size()) {
    return nullptr;
  }
  return &authoringSlots_[id.value];
}

void ParticleEffectRegistry::BakeLuts(const EffectId id) noexcept {
  if (!id.IsValid() || id.value >= effects_.size()) {
    return;
  }
  ParticleEffectDef& effect = effects_[id.value];
  const EffectAuthoringData& auth = authoringSlots_[id.value];
  const std::uint32_t layerCount = std::min(effect.layerCount, kMaxLayersPerEffect);
  for (std::uint32_t i = 0U; i < layerCount; ++i) {
    const LayerAuthoringData* la = (i < auth.layers.size()) ? &auth.layers[i] : nullptr;
    BakeSingleLayer(effect.layers[i], la);
  }
  ApplyLayerSoloMute(effect, auth);
}

std::uint32_t ParticleEffectRegistry::EffectCount() const noexcept {
  return (effects_.size() > 1U) ? static_cast<std::uint32_t>(effects_.size() - 1U) : 0U;
}

std::string_view ParticleEffectRegistry::EffectName(const EffectId id) const noexcept {
  if (!id.IsValid() || id.value >= authoringSlots_.size()) {
    return {};
  }
  return authoringSlots_[id.value].name;
}

void ParticleEffectRegistry::ClearSceneScoped() noexcept {
  for (std::size_t i = 1U; i < effects_.size(); ++i) {
    if (effects_[i].sceneScoped) {
      effects_[i].valid = false;
      effects_[i].layerCount = 0U;
      authoringSlots_[i].layers.clear();
      authoringSlots_[i].dirty = false;
    }
  }
  ++definitionGeneration_;
}

void ParticleEffectRegistry::BakeFloatLut(const std::vector<FloatKeyframe>& keys, const CurveInterp interp,
                                          BakedFloatLut& out, const float defaultValue) noexcept {
  out.interp = interp;
  if (keys.empty()) {
    out.FillConstant(defaultValue);
    return;
  }
  const auto byTime = [](const FloatKeyframe& a, const FloatKeyframe& b) noexcept { return a.t < b.t; };
  const bool hasNonFiniteT =
      std::ranges::any_of(keys, [](const FloatKeyframe& k) noexcept { return !std::isfinite(k.t); });
  std::vector<FloatKeyframe> sorted;
  const std::vector<FloatKeyframe>* src = &keys;
  if (hasNonFiniteT) {
    sorted.reserve(keys.size());
    for (const FloatKeyframe& k : keys) {
      if (std::isfinite(k.t)) {
        sorted.push_back(k);
      }
    }
    if (sorted.empty()) {
      out.FillConstant(defaultValue);
      return;
    }
    if (!std::is_sorted(sorted.begin(), sorted.end(), byTime)) {
      std::stable_sort(sorted.begin(), sorted.end(), byTime);
    }
    src = &sorted;
  } else if (!std::is_sorted(keys.begin(), keys.end(), byTime)) {
    sorted = keys;
    std::stable_sort(sorted.begin(), sorted.end(), byTime);
    src = &sorted;
  }
  const float invMax = 1.0F / static_cast<float>(kLutLastIndex);
  for (std::uint32_t i = 0U; i <= kLutLastIndex; ++i) {
    const float t = static_cast<float>(i) * invMax;
    out.samples[i] = EvaluateFloatKeyframes(*src, interp, t);
  }
  out.samples[kLutSampleCount - 1U] = out.samples[kLutLastIndex];
}

void ParticleEffectRegistry::BakeColorLut(const std::vector<ColorKeyframe>& keys, const CurveInterp interp,
                                          BakedColorLut& out) noexcept {
  out.interp = interp;
  if (keys.empty()) {
    out.FillConstant(SDL_FColor{1.0F, 1.0F, 1.0F, 1.0F});
    return;
  }
  const auto byTime = [](const ColorKeyframe& a, const ColorKeyframe& b) noexcept { return a.t < b.t; };
  const bool hasNonFiniteT =
      std::ranges::any_of(keys, [](const ColorKeyframe& k) noexcept { return !std::isfinite(k.t); });
  std::vector<ColorKeyframe> sorted;
  const std::vector<ColorKeyframe>* src = &keys;
  if (hasNonFiniteT) {
    sorted.reserve(keys.size());
    for (const ColorKeyframe& k : keys) {
      if (std::isfinite(k.t)) {
        sorted.push_back(k);
      }
    }
    if (sorted.empty()) {
      out.FillConstant(SDL_FColor{1.0F, 1.0F, 1.0F, 1.0F});
      return;
    }
    if (!std::is_sorted(sorted.begin(), sorted.end(), byTime)) {
      std::stable_sort(sorted.begin(), sorted.end(), byTime);
    }
    src = &sorted;
  } else if (!std::is_sorted(keys.begin(), keys.end(), byTime)) {
    sorted = keys;
    std::stable_sort(sorted.begin(), sorted.end(), byTime);
    src = &sorted;
  }
  const float invMax = 1.0F / static_cast<float>(kLutLastIndex);
  for (std::uint32_t i = 0U; i <= kLutLastIndex; ++i) {
    const float t = static_cast<float>(i) * invMax;
    out.samples[i] = EvaluateColorKeyframes(*src, interp, t);
  }
  out.samples[kLutSampleCount - 1U] = out.samples[kLutLastIndex];
}

void ParticleEffectRegistry::RebuildFlipbookUvs(EmitterLayerDef& layer, const UvRect baseRect) noexcept {
  const std::uint32_t cols = std::max<std::uint32_t>(1U, layer.flipbookCols);
  const std::uint32_t rows = std::max<std::uint32_t>(1U, layer.flipbookRows);
  const std::uint32_t total = std::min<std::uint32_t>(cols * rows, kMaxFlipbookFrames);
  const float cellW = (baseRect.u1 - baseRect.u0) / static_cast<float>(cols);
  const float cellH = (baseRect.v1 - baseRect.v0) / static_cast<float>(rows);

  for (std::uint32_t idx = 0U; idx < total; ++idx) {
    const std::uint32_t col = idx % cols;
    const std::uint32_t row = idx / cols;
    const float u0 = baseRect.u0 + (static_cast<float>(col) * cellW);
    const float v0 = baseRect.v0 + (static_cast<float>(row) * cellH);
    layer.uvFrames[idx] = UvRect{u0, v0, u0 + cellW, v0 + cellH};
  }
  layer.uvFrameCount = static_cast<std::uint16_t>(total);
}

std::uint32_t ParticleEffectRegistry::ComputeLayerFeatureMask(const EmitterLayerDef& layer) noexcept {
  std::uint32_t mask = LayerFeatureMask::kNone;
  if (layer.drag > kEpsilon) {
    mask |= LayerFeatureMask::kDrag;
  }
  if (std::abs(layer.gravityX) > kEpsilon || std::abs(layer.gravityY) > kEpsilon) {
    mask |= LayerFeatureMask::kGravity;
  }
  if (std::abs(layer.angVel.min) > kEpsilon || std::abs(layer.angVel.max) > kEpsilon) {
    mask |= LayerFeatureMask::kRotation;
  }
  if (IsNonUniformFloatLut(layer.speedLut, 1.0F)) {
    mask |= LayerFeatureMask::kSpeedCurve;
  }
  if (IsNonUniformFloatLut(layer.rotLut, 1.0F)) {
    mask |= LayerFeatureMask::kRotCurve;
  }
  if (layer.attractorMask != 0U) {
    mask |= LayerFeatureMask::kAttractors;
  }
  if (layer.hasHeight) {
    mask |= LayerFeatureMask::kHeight25D;
  }
  return mask;
}

}  // namespace octarine::particles
