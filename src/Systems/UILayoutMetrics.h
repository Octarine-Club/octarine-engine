#pragma once

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <glm/glm.hpp>
#include <limits>
#include <list>
#include <string>
#include <string_view>
#include <unordered_map>

#include "AssetManager/AssetManager.h"
#include "AssetManager/GlyphAtlas.h"
#include "Components/SpriteComponent.h"
#include "Components/SquarePrimitiveComponent.h"
#include "Components/TextLabelComponent.h"
#include "Components/UIAnchorComponent.h"
#include "Components/UIButtonComponent.h"
#include "Components/UICanvasComponent.h"
#include "Components/UIClipComponent.h"
#include "Components/UIFlexComponent.h"
#include "Components/UIFocusComponent.h"
#include "Components/UILayoutBoxComponent.h"
#include "Components/UIRectComponent.h"
#include "Components/UIScrollComponent.h"
#include "Components/UIStyleStateComponent.h"
#include "Components/UIZIndexComponent.h"
#include "ECS/Query.h"
#include "ECS/Registry.h"
#include "Game/GameConfig.h"
#include "Renderer/RenderQueue.h"

namespace octarine::ui {

inline constexpr float kMinUiScale = 0.25f;
inline constexpr float kMaxUiScale = 4.0f;

[[nodiscard]] inline float ClampUserUiScale(const float scale) noexcept {
  if (!std::isfinite(scale) || scale <= 0.0f) return 1.0f;
  return std::clamp(scale, kMinUiScale, kMaxUiScale);
}

[[nodiscard]] inline bool ShouldSnapAutoUiScale(const GameConfig& cfg) noexcept {
  const auto& opts = cfg.GetEngineOptions();
  if (opts.uiScaleMode == UiScaleMode::Integer) return true;
  if (opts.uiScaleMode == UiScaleMode::Fractional) return false;
  return opts.presentationMode == PresentationMode::Expand;
}

[[nodiscard]] inline float ResolveAutoUiScale(const GameConfig& cfg) noexcept {
  if ((!cfg.HasExplicitBaseResolution() && !cfg.HasLoadedConfig()) || cfg.windowWidth <= 0 || cfg.windowHeight <= 0) {
    return 1.0f;
  }
  const int baseW = cfg.GetBaseWidth();
  const int baseH = cfg.GetBaseHeight();
  if (baseW <= 0 || baseH <= 0) return 1.0f;
  const float sx = static_cast<float>(cfg.windowWidth) / static_cast<float>(baseW);
  const float sy = static_cast<float>(cfg.windowHeight) / static_cast<float>(baseH);
  float raw = std::min(sx, sy);
  if (!std::isfinite(raw) || raw <= 0.0f) return 1.0f;
  if (raw >= 1.0f && ShouldSnapAutoUiScale(cfg)) {
    raw = std::floor(raw);
  }
  return std::clamp(raw, kMinUiScale, kMaxUiScale);
}

[[nodiscard]] inline float ResolveUiScale(const GameConfig& cfg) noexcept {
  return std::clamp(ResolveAutoUiScale(cfg) * ClampUserUiScale(cfg.GetEngineOptions().uiScale), kMinUiScale,
                    kMaxUiScale);
}

[[nodiscard]] inline float ResolveUiScale(const Registry* registry) noexcept {
  if (registry == nullptr) return 1.0f;
  const auto* cfg = registry->TryGet<GameConfig>();
  return cfg != nullptr ? ResolveUiScale(*cfg) : 1.0f;
}

inline float ParseFontPixelSize(const std::string& fontId) {
  static constexpr float kFallbackFontPixelSize = 16.0f;
  const auto dash = fontId.rfind('-');
  if (dash == std::string::npos || dash + 1 >= fontId.size()) return kFallbackFontPixelSize;
  char* endPtr = nullptr;
  const float parsed = std::strtof(fontId.c_str() + dash + 1, &endPtr);
  return (endPtr != fontId.c_str() + dash + 1 && std::isfinite(parsed) && parsed > 0.0f) ? parsed
                                                                                         : kFallbackFontPixelSize;
}

inline bool IsUtf8ContinuationByte(const char c) {
  static constexpr unsigned char kUtf8ContMask = 0xC0u;
  static constexpr unsigned char kUtf8ContTag = 0x80u;
  return (static_cast<unsigned char>(c) & kUtf8ContMask) == kUtf8ContTag;
}

inline bool DecodeUtf8TwoByte(const std::string_view text, const unsigned char b0, std::size_t& index,
                              std::uint32_t& outCodepoint) noexcept {
  if (index + 1 >= text.size() || !IsUtf8ContinuationByte(text[index + 1])) return false;
  const std::uint32_t cp =
      ((static_cast<std::uint32_t>(b0 & 0x1Fu) << 6u) | (static_cast<unsigned char>(text[index + 1]) & 0x3Fu));
  if (cp < 0x80u) return false;
  outCodepoint = cp;
  index += 2;
  return true;
}

inline bool DecodeUtf8ThreeByte(const std::string_view text, const unsigned char b0, std::size_t& index,
                                std::uint32_t& outCodepoint) noexcept {
  if (index + 2 >= text.size()) return false;
  if (!IsUtf8ContinuationByte(text[index + 1]) || !IsUtf8ContinuationByte(text[index + 2])) return false;
  const std::uint32_t cp = ((static_cast<std::uint32_t>(b0 & 0x0Fu) << 12u) |
                            (static_cast<std::uint32_t>(static_cast<unsigned char>(text[index + 1]) & 0x3Fu) << 6u) |
                            (static_cast<unsigned char>(text[index + 2]) & 0x3Fu));
  if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) return false;
  outCodepoint = cp;
  index += 3;
  return true;
}

inline bool DecodeUtf8FourByte(const std::string_view text, const unsigned char b0, std::size_t& index,
                               std::uint32_t& outCodepoint) noexcept {
  if (index + 3 >= text.size()) return false;
  if (!IsUtf8ContinuationByte(text[index + 1]) || !IsUtf8ContinuationByte(text[index + 2]) ||
      !IsUtf8ContinuationByte(text[index + 3])) {
    return false;
  }
  const std::uint32_t cp = ((static_cast<std::uint32_t>(b0 & 0x07u) << 18u) |
                            (static_cast<std::uint32_t>(static_cast<unsigned char>(text[index + 1]) & 0x3Fu) << 12u) |
                            (static_cast<std::uint32_t>(static_cast<unsigned char>(text[index + 2]) & 0x3Fu) << 6u) |
                            (static_cast<unsigned char>(text[index + 3]) & 0x3Fu));
  if (cp < 0x10000u || cp > 0x10FFFFu) return false;
  outCodepoint = cp;
  index += 4;
  return true;
}

// Decodes the next UTF-8 codepoint starting at `index` in `text`.
// Fast-paths 1-byte ASCII; validates multi-byte sequences (no overlongs, surrogates, or > U+10FFFF).
// Advances `index` past the decoded sequence and returns true on success, or returns false on invalid/truncated UTF-8.
inline bool DecodeNextUtf8Codepoint(const std::string_view text, std::size_t& index,
                                    std::uint32_t& outCodepoint) noexcept {
  if (index >= text.size()) return false;
  const auto b0 = static_cast<unsigned char>(text[index]);
  if (b0 < 0x80u) {
    outCodepoint = b0;
    ++index;
    return true;
  }
  if ((b0 & 0xE0u) == 0xC0u) return DecodeUtf8TwoByte(text, b0, index, outCodepoint);
  if ((b0 & 0xF0u) == 0xE0u) return DecodeUtf8ThreeByte(text, b0, index, outCodepoint);
  if ((b0 & 0xF8u) == 0xF0u) return DecodeUtf8FourByte(text, b0, index, outCodepoint);
  return false;
}

inline bool TryCopyPseudoPlaceholder(const std::string_view input, std::size_t& idx, std::string& body,
                                     std::size_t& visibleCount) {
  if (input[idx] != '{') return false;
  const std::size_t closePos = input.find('}', idx + 1);
  if (closePos == std::string_view::npos) return false;
  const std::size_t nextOpen = input.find('{', idx + 1);
  const std::size_t nextNl = input.find('\n', idx + 1);
  if ((nextOpen != std::string_view::npos && nextOpen < closePos) ||
      (nextNl != std::string_view::npos && nextNl < closePos)) {
    return false;
  }
  const std::size_t len = closePos - idx + 1;
  body.append(input.substr(idx, len));
  visibleCount += len;
  idx = closePos + 1;
  return true;
}

// Transforms ASCII UI copy into accented pseudo-localized strings expanded by ~35% (e.g.
// "[!! Ẅöŕď !!]") while preserving `{placeholder}` format tokens verbatim for i18n layout testing.
inline std::string PseudoLocalize(const std::string_view input) {
  if (input.empty()) return {};

  static constexpr std::string_view kUpper[26] = {
      "\xC3\x80",     "\xC6\x81",     "\xC3\x87",     "\xC4\x8E", "\xC3\x89", "\xC6\x91",     "\xC4\x9E",
      "\xC4\xA4",     "\xC3\x8E",     "\xC4\xB4",     "\xC4\xB6", "\xC4\xBB", "\xE1\xB8\xBE", "\xC3\x91",
      "\xC3\x96",     "\xC6\xA4",     "\xC7\xAA",     "\xC5\x94", "\xC5\xA0", "\xC5\xA2",     "\xC3\x9B",
      "\xE1\xB9\xBC", "\xE1\xBA\x84", "\xE1\xBA\x8C", "\xC3\x9D", "\xC5\xBD",
  };
  static constexpr std::string_view kLower[26] = {
      "\xC3\xA0",     "\xC6\x80",     "\xC3\xA7",     "\xC4\x8F", "\xC3\xA9", "\xC6\x92",     "\xC4\x9F",
      "\xC4\xA5",     "\xC3\xAE",     "\xC4\xB5",     "\xC4\xB7", "\xC4\xBC", "\xE1\xB8\xBF", "\xC3\xB1",
      "\xC3\xB6",     "\xC6\xA5",     "\xC7\xAB",     "\xC5\x95", "\xC5\xA1", "\xC5\xA3",     "\xC3\xBB",
      "\xE1\xB9\xBD", "\xE1\xBA\x85", "\xE1\xBA\x8D", "\xC3\xBD", "\xC5\xBE",
  };

  std::string body;
  body.reserve(input.size() * 2 + 16);
  std::size_t visibleCount = 0;
  std::size_t idx = 0;
  while (idx < input.size()) {
    if (TryCopyPseudoPlaceholder(input, idx, body, visibleCount)) continue;
    const char ch = input[idx++];
    if (ch >= 'A' && ch <= 'Z') {
      body.append(kUpper[static_cast<std::size_t>(ch - 'A')]);
    } else if (ch >= 'a' && ch <= 'z') {
      body.append(kLower[static_cast<std::size_t>(ch - 'a')]);
    } else {
      body.push_back(ch);
    }
    if (!IsUtf8ContinuationByte(ch)) ++visibleCount;
  }

  static constexpr std::string_view kPrefix = "[!! ";
  static constexpr std::string_view kSuffix = " !!]";
  const std::size_t wrapperChars = kPrefix.size() + kSuffix.size();
  const std::size_t targetExtra = static_cast<std::size_t>(std::ceil(static_cast<double>(visibleCount) * 0.35));
  const std::size_t padCount = targetExtra > wrapperChars ? (targetExtra - wrapperChars) : 0;

  std::string out;
  out.reserve(kPrefix.size() + body.size() + padCount + 1 + kSuffix.size());
  out.append(kPrefix);
  out.append(body);
  if (padCount > 0) {
    out.push_back(' ');
    out.append(padCount > 1 ? padCount - 1 : 1, '~');
  }
  out.append(kSuffix);
  return out;
}

[[nodiscard]] inline float ClampFiniteNonNegativeFloat(const double value) noexcept {
  if (!std::isfinite(value) || value <= 0.0) return 0.0f;
  return static_cast<float>(std::min(value, static_cast<double>(std::numeric_limits<float>::max())));
}

inline void FlushWordToWrappedLine(const float wordW, const float spaceW, const float maxW, float& currentLineW,
                                   float& maxLineW, int& lines) {
  if (wordW <= 0.0f) return;
  const float neededSpace = (currentLineW > 0.0f) ? spaceW : 0.0f;
  if (maxW > 0.0f && currentLineW > 0.0f && (currentLineW + neededSpace + wordW) > maxW) {
    maxLineW = std::max(maxLineW, currentLineW);
    currentLineW = wordW;
    if (lines < std::numeric_limits<int>::max()) ++lines;
  } else {
    currentLineW += neededSpace + wordW;
  }
}

inline glm::vec2 MeasureFallbackText(const std::string& text, const float fontSize, const int wrapWidth = 0) {
  static constexpr float kFallbackFontSize = 16.0f;
  static constexpr float kCharWidthFactor = 0.55f;
  const float safeFontSize = (std::isfinite(fontSize) && fontSize > 0.0f) ? fontSize : kFallbackFontSize;
  const float charW = safeFontSize * kCharWidthFactor;
  const float maxW = wrapWidth > 0 ? static_cast<float>(wrapWidth) : 0.0f;
  float maxLineW = 0.0f;
  float currentLineW = 0.0f;
  float wordW = 0.0f;
  int lines = 1;
  for (const char c : text) {
    if (IsUtf8ContinuationByte(c)) continue;
    if (c == '\n') {
      FlushWordToWrappedLine(wordW, charW, maxW, currentLineW, maxLineW, lines);
      wordW = 0.0f;
      maxLineW = std::max(maxLineW, currentLineW);
      currentLineW = 0.0f;
      if (lines < std::numeric_limits<int>::max()) ++lines;
    } else if (c == ' ' || c == '\t') {
      FlushWordToWrappedLine(wordW, charW, maxW, currentLineW, maxLineW, lines);
      wordW = 0.0f;
    } else {
      wordW += charW;
    }
  }
  FlushWordToWrappedLine(wordW, charW, maxW, currentLineW, maxLineW, lines);
  maxLineW = std::max(maxLineW, currentLineW);
  if (maxW > 0.0f) maxLineW = std::min(maxLineW, maxW);
  const float outW = std::isfinite(maxLineW) ? std::ceil(std::max(0.0f, maxLineW)) : std::numeric_limits<float>::max();
  const double totalH = static_cast<double>(lines) * static_cast<double>(safeFontSize);
  const float outH = ClampFiniteNonNegativeFloat(std::ceil(totalH));
  return {outW, outH};
}

struct FontMetricsIdentity {
  const void* handle = nullptr;
  std::uint64_t generation = 0;
  float baseSizePx = 0.0f;
};

struct AtlasGlyphMetrics {
  float advance = 0.0f;
};

// Pure CPU interface decoupling UI text & glyph measurement from SDL3_ttf (TTF_Font*)
// and texture/surface-backed glyph atlases. Runtime callers use AssetManagerGlyphMetricsProvider
// or GlyphAtlasMetricsAdapter; tests and fuzzers can supply synthetic CPU providers.
class IGlyphMetricsProvider {
 public:
  IGlyphMetricsProvider() = default;
  virtual ~IGlyphMetricsProvider() = default;
  IGlyphMetricsProvider(const IGlyphMetricsProvider&) = delete;
  IGlyphMetricsProvider& operator=(const IGlyphMetricsProvider&) = delete;
  IGlyphMetricsProvider(IGlyphMetricsProvider&&) = delete;
  IGlyphMetricsProvider& operator=(IGlyphMetricsProvider&&) = delete;

  [[nodiscard]] virtual bool IsLinearScaleMode() const noexcept = 0;
  [[nodiscard]] virtual bool HasLoadedGlyphAtlas(const std::string& fontId) const = 0;
  [[nodiscard]] virtual int AtlasLineSkip(const std::string& fontId) const = 0;
  [[nodiscard]] virtual bool QueryAtlasGlyph(const std::string& fontId, std::uint32_t codepoint,
                                             AtlasGlyphMetrics& outGlyph) const = 0;
  [[nodiscard]] virtual float QueryAtlasKerning(const std::string& /*fontId*/, std::uint32_t /*prevCodepoint*/,
                                                std::uint32_t /*codepoint*/) const {
    return 0.0f;
  }
  [[nodiscard]] virtual bool QueryBaseFont(const std::string& fontId, FontMetricsIdentity& outIdentity) const = 0;
  [[nodiscard]] virtual bool MeasureScaledText(const std::string& fontId, float effScale, const std::string& text,
                                               bool wrapped, int wrapWidth, int& outWidth, int& outHeight) const = 0;
};

// Thin runtime adapter exposing a loaded GlyphAtlas through IGlyphMetricsProvider.
class GlyphAtlasMetricsAdapter final : public IGlyphMetricsProvider {
 public:
  explicit GlyphAtlasMetricsAdapter(const GlyphAtlas& atlas) noexcept : atlas_(atlas) {}

  [[nodiscard]] bool IsLinearScaleMode() const noexcept override { return false; }

  [[nodiscard]] bool HasLoadedGlyphAtlas(const std::string& /*fontId*/) const override { return atlas_.IsLoaded(); }

  [[nodiscard]] int AtlasLineSkip(const std::string& /*fontId*/) const override { return atlas_.LineSkip(); }

  [[nodiscard]] bool QueryAtlasGlyph(const std::string& /*fontId*/, const std::uint32_t codepoint,
                                     AtlasGlyphMetrics& outGlyph) const override {
    const auto* g = atlas_.Find(codepoint);
    if (g == nullptr) return false;
    outGlyph.advance = g->advance;
    return true;
  }

  [[nodiscard]] bool QueryBaseFont(const std::string& /*fontId*/, FontMetricsIdentity& /*outIdentity*/) const override {
    return false;
  }

  [[nodiscard]] bool MeasureScaledText(const std::string& /*fontId*/, float /*effScale*/, const std::string& /*text*/,
                                       bool /*wrapped*/, int /*wrapWidth*/, int& /*outWidth*/,
                                       int& /*outHeight*/) const override {
    return false;
  }

 private:
  const GlyphAtlas& atlas_;
};

// Thin runtime adapter exposing AssetManager's GlyphAtlas and SDL3_ttf fonts through IGlyphMetricsProvider.
class AssetManagerGlyphMetricsProvider final : public IGlyphMetricsProvider {
 public:
  explicit AssetManagerGlyphMetricsProvider(const AssetManager& assetMgr,
                                            const std::string* pinnedFontId = nullptr) noexcept
      : asset_mgr_(assetMgr), pinned_font_id_(pinnedFontId) {}

  [[nodiscard]] bool IsLinearScaleMode() const noexcept override {
    return asset_mgr_.GetEffectiveScaleMode() == SDL_SCALEMODE_LINEAR;
  }

  [[nodiscard]] bool HasLoadedGlyphAtlas(const std::string& fontId) const override {
    const GlyphAtlas* atlas = ResolveGlyphAtlas(fontId);
    return atlas != nullptr && atlas->IsLoaded();
  }

  [[nodiscard]] int AtlasLineSkip(const std::string& fontId) const override {
    const GlyphAtlas* atlas = ResolveGlyphAtlas(fontId);
    return atlas != nullptr ? atlas->LineSkip() : 1;
  }

  [[nodiscard]] bool QueryAtlasGlyph(const std::string& fontId, const std::uint32_t codepoint,
                                     AtlasGlyphMetrics& outGlyph) const override {
    const GlyphAtlas* atlas = ResolveGlyphAtlas(fontId);
    if (atlas == nullptr) return false;
    const auto* g = atlas->Find(codepoint);
    if (g == nullptr) return false;
    outGlyph.advance = g->advance;
    return true;
  }

  [[nodiscard]] bool QueryBaseFont(const std::string& fontId, FontMetricsIdentity& outIdentity) const override {
    TTF_Font* baseFont = asset_mgr_.GetFont(fontId);
    if (baseFont == nullptr) return false;
    outIdentity.handle = baseFont;
    outIdentity.generation = asset_mgr_.FontGeneration();
    outIdentity.baseSizePx = TTF_GetFontSize(baseFont);
    return true;
  }

  [[nodiscard]] bool MeasureScaledText(const std::string& fontId, const float effScale, const std::string& text,
                                       const bool wrapped, const int wrapWidth, int& outWidth,
                                       int& outHeight) const override {
    TTF_Font* scaledFont = asset_mgr_.GetFontScaled(fontId, effScale);
    if (scaledFont == nullptr) return false;
    return wrapped ? TTF_GetStringSizeWrapped(scaledFont, text.c_str(), 0, wrapWidth, &outWidth, &outHeight)
                   : TTF_GetStringSize(scaledFont, text.c_str(), 0, &outWidth, &outHeight);
  }

 private:
  [[nodiscard]] const GlyphAtlas* ResolveGlyphAtlas(const std::string& fontId) const {
    if (pinned_font_id_ == &fontId) {
      if (!pinned_atlas_resolved_) {
        pinned_atlas_ = asset_mgr_.GetGlyphAtlas(fontId);
        pinned_atlas_resolved_ = true;
      }
      return pinned_atlas_;
    }
    return asset_mgr_.GetGlyphAtlas(fontId);
  }

  const AssetManager& asset_mgr_;
  const std::string* pinned_font_id_ = nullptr;
  mutable const GlyphAtlas* pinned_atlas_ = nullptr;
  mutable bool pinned_atlas_resolved_ = false;
};

struct TextMeasureKeyView {
  const void* baseFont = nullptr;
  std::uint64_t fontGen = 0;
  int baseSizeKey = 0;
  int scaleKey = 100;
  int wrapLen = 0;
  bool wrapped = false;
  std::string_view fontId{};
  std::string_view text{};
};

// Bounded LRU cache for scalable font text measurements, keyed by opaque font identity,
// generation, quantized scale, wrap mode/width, font id, and text bytes.
class TextMeasureCache {
 public:
  static constexpr std::size_t kDefaultMaxEntries = 1024;

  explicit TextMeasureCache(const std::size_t maxEntries = kDefaultMaxEntries) noexcept : max_entries_(maxEntries) {}
  ~TextMeasureCache() = default;
  TextMeasureCache(const TextMeasureCache&) = delete;
  TextMeasureCache& operator=(const TextMeasureCache&) = delete;
  TextMeasureCache(TextMeasureCache&&) = delete;
  TextMeasureCache& operator=(TextMeasureCache&&) = delete;

  [[nodiscard]] bool Find(const TextMeasureKeyView& view, glm::vec2& outSize) {
    const auto it = map_.find(view);
    if (it == map_.end()) return false;
    lru_.splice(lru_.begin(), lru_, it->second);
    outSize = it->second->size;
    return true;
  }

  void Insert(const TextMeasureKeyView& view, const std::string& fontId, const std::string& text,
              const glm::vec2 size) {
    if (max_entries_ == 0) return;
    if (const auto existing = map_.find(view); existing != map_.end()) {
      existing->second->size = size;
      lru_.splice(lru_.begin(), lru_, existing->second);
      return;
    }
    if (lru_.size() >= max_entries_) {
      map_.erase(&lru_.back().key);
      lru_.pop_back();
    }
    CacheKey ownedKey{view.baseFont, view.fontGen, view.baseSizeKey, view.scaleKey,
                      view.wrapLen,  view.wrapped, fontId,           text};
    lru_.push_front(CacheNode{std::move(ownedKey), size});
    map_.emplace(&lru_.front().key, lru_.begin());
  }

  void Clear() noexcept {
    map_.clear();
    lru_.clear();
  }

  [[nodiscard]] std::size_t Size() const noexcept { return lru_.size(); }

 private:
  struct CacheKey {
    const void* baseFont = nullptr;
    std::uint64_t fontGen = 0;
    int baseSizeKey = 0;
    int scaleKey = 100;
    int wrapLen = 0;
    bool wrapped = false;
    std::string fontId{};
    std::string text{};
    [[nodiscard]] TextMeasureKeyView View() const noexcept {
      return {baseFont, fontGen, baseSizeKey, scaleKey, wrapLen, wrapped, fontId, text};
    }
  };

  struct CacheKeyPtrHash {
    using is_transparent = void;
    static std::size_t HashView(const TextMeasureKeyView& k) noexcept {
      std::size_t h = std::hash<const void*>{}(k.baseFont);
      h ^= std::hash<std::uint64_t>{}(k.fontGen) + 0x9e3779b9u + (h << 6u) + (h >> 2u);
      h ^= std::hash<int>{}(k.baseSizeKey) + 0x9e3779b9u + (h << 6u) + (h >> 2u);
      h ^= std::hash<int>{}(k.scaleKey) + 0x9e3779b9u + (h << 6u) + (h >> 2u);
      h ^= std::hash<int>{}(k.wrapLen) + 0x9e3779b9u + (h << 6u) + (h >> 2u);
      h ^= std::hash<bool>{}(k.wrapped) + 0x9e3779b9u + (h << 6u) + (h >> 2u);
      h ^= std::hash<std::string_view>{}(k.fontId) + 0x9e3779b9u + (h << 6u) + (h >> 2u);
      h ^= std::hash<std::string_view>{}(k.text) + 0x9e3779b9u + (h << 6u) + (h >> 2u);
      return h;
    }
    std::size_t operator()(const CacheKey* k) const noexcept { return HashView(k->View()); }
    std::size_t operator()(const TextMeasureKeyView& k) const noexcept { return HashView(k); }
  };

  struct CacheKeyPtrEq {
    using is_transparent = void;
    static bool EqView(const TextMeasureKeyView& a, const TextMeasureKeyView& b) noexcept {
      return a.baseFont == b.baseFont && a.fontGen == b.fontGen && a.baseSizeKey == b.baseSizeKey &&
             a.scaleKey == b.scaleKey && a.wrapLen == b.wrapLen && a.wrapped == b.wrapped && a.fontId == b.fontId &&
             a.text == b.text;
    }
    bool operator()(const CacheKey* a, const CacheKey* b) const noexcept { return EqView(a->View(), b->View()); }
    bool operator()(const CacheKey* a, const TextMeasureKeyView& b) const noexcept { return EqView(a->View(), b); }
    bool operator()(const TextMeasureKeyView& a, const CacheKey* b) const noexcept { return EqView(a, b->View()); }
  };

  struct CacheNode {
    CacheKey key;
    glm::vec2 size;
  };

  std::size_t max_entries_ = kDefaultMaxEntries;
  std::list<CacheNode> lru_{};
  std::unordered_map<const CacheKey*, std::list<CacheNode>::iterator, CacheKeyPtrHash, CacheKeyPtrEq> map_{};
};

inline TextMeasureCache& DefaultTextMeasureCache() {
  static TextMeasureCache s_cache{};
  return s_cache;
}

inline glm::vec2 MeasureFromAtlas(const IGlyphMetricsProvider& provider, const std::string& fontId,
                                  const std::string_view text) {
  double totalW = 0.0;
  std::size_t idx = 0;
  bool hasPrev = false;
  std::uint32_t prevCp = 0;
  while (idx < text.size()) {
    std::uint32_t cp = 0;
    if (!DecodeNextUtf8Codepoint(text, idx, cp)) {
      return {-1.0f, -1.0f};
    }
    AtlasGlyphMetrics glyph{};
    if (!provider.QueryAtlasGlyph(fontId, cp, glyph) || !std::isfinite(glyph.advance)) {
      return {-1.0f, -1.0f};
    }
    if (hasPrev) {
      const float kern = provider.QueryAtlasKerning(fontId, prevCp, cp);
      if (!std::isfinite(kern)) return {-1.0f, -1.0f};
      totalW += static_cast<double>(kern);
    }
    totalW += static_cast<double>(glyph.advance);
    prevCp = cp;
    hasPrev = true;
  }
  const float outW = ClampFiniteNonNegativeFloat(std::ceil(std::max(0.0, totalW)));
  const float outH = static_cast<float>(std::max(1, provider.AtlasLineSkip(fontId)));
  return {outW, outH};
}

inline glm::vec2 MeasureFromAtlas(const GlyphAtlas& atlas, const std::string& text) {
  static const std::string kEmptyFontId{};
  const GlyphAtlasMetricsAdapter adapter(atlas);
  return MeasureFromAtlas(adapter, kEmptyFontId, text);
}

[[nodiscard]] inline int QuantizeFontBaseSizeKey(const float baseSizePx) noexcept {
  constexpr int kMaxBaseSizeKey = 1000000;
  if (std::isnan(baseSizePx) || baseSizePx <= 0.0F) return 0;
  if (!std::isfinite(baseSizePx)) return kMaxBaseSizeKey;
  const double scaled = std::clamp(static_cast<double>(baseSizePx) * 100.0, 0.0, static_cast<double>(kMaxBaseSizeKey));
  return static_cast<int>(std::lround(scaled));
}

inline int QuantizeFontScaleKey(const float scale) {
  constexpr int kMinScaleKey = 10;
  constexpr int kMaxScaleKey = 800;
  constexpr int kUnitScaleMin = 99;
  constexpr int kUnitScaleMax = 101;
  if (std::isnan(scale)) return 100;
  if (!std::isfinite(scale)) return scale > 0.0F ? kMaxScaleKey : kMinScaleKey;
  const double scaled = std::clamp(static_cast<double>(scale) * 100.0, static_cast<double>(kMinScaleKey),
                                   static_cast<double>(kMaxScaleKey));
  const int key = std::clamp(static_cast<int>(std::lround(scaled)), kMinScaleKey, kMaxScaleKey);
  return (key >= kUnitScaleMin && key <= kUnitScaleMax) ? 100 : key;
}

inline int ResolveIntegerAtlasScale(const float scale) {
  const float rounded = std::round(scale);
  if (rounded >= 1.0F && rounded <= 4.0F && std::abs(scale - rounded) <= 0.01F) {
    return static_cast<int>(rounded);
  }
  return 0;
}

inline glm::vec2 MeasureTtfFontText(const IGlyphMetricsProvider& provider, const TextLabelComponent& label,
                                    const float effScale, const bool hasNewline, const int effWrapWidth,
                                    TextMeasureCache& cache) {
  FontMetricsIdentity fontIdentity{};
  if (!provider.QueryBaseFont(label.fontId, fontIdentity) || fontIdentity.handle == nullptr) {
    return {-1.0f, -1.0f};
  }

  const bool wrapped = effWrapWidth > 0 || hasNewline;
  const int wrapLen = effWrapWidth > 0 ? effWrapWidth : 0;
  const TextMeasureKeyView view{fontIdentity.handle,
                                fontIdentity.generation,
                                QuantizeFontBaseSizeKey(fontIdentity.baseSizePx),
                                QuantizeFontScaleKey(effScale),
                                wrapLen,
                                wrapped,
                                label.fontId,
                                label.text};
  glm::vec2 cached{};
  if (cache.Find(view, cached)) {
    return cached;
  }

  int w = 0;
  int h = 0;
  if (!provider.MeasureScaledText(label.fontId, effScale, label.text, wrapped, wrapLen, w, h) || w < 0 || h < 0) {
    return {-1.0f, -1.0f};
  }
  const glm::vec2 result{static_cast<float>(w), static_cast<float>(h)};
  cache.Insert(view, label.fontId, label.text, result);
  return result;
}

inline glm::vec2 MeasureTtfFontText(const IGlyphMetricsProvider& provider, const TextLabelComponent& label,
                                    const float effScale, const bool hasNewline, const int effWrapWidth) {
  return MeasureTtfFontText(provider, label, effScale, hasNewline, effWrapWidth, DefaultTextMeasureCache());
}

inline glm::vec2 MeasureTtfFontText(const AssetManager& assetMgr, const TextLabelComponent& label, const float effScale,
                                    const bool hasNewline, const int effWrapWidth) {
  const AssetManagerGlyphMetricsProvider provider(assetMgr);
  return MeasureTtfFontText(provider, label, effScale, hasNewline, effWrapWidth, DefaultTextMeasureCache());
}

inline glm::vec2 TryMeasureGlyphAtlas(const IGlyphMetricsProvider& provider, const TextLabelComponent& label,
                                      const float effScale, const int effWrap, const bool hasNewline) {
  if (effWrap > 0 || hasNewline) {
    return {-1.0f, -1.0f};
  }
  const int intScale = ResolveIntegerAtlasScale(effScale);
  if (intScale == 0) {
    return {-1.0f, -1.0f};
  }
  if (intScale > 1 && provider.IsLinearScaleMode()) {
    return {-1.0f, -1.0f};
  }
  if (!provider.HasLoadedGlyphAtlas(label.fontId)) {
    return {-1.0f, -1.0f};
  }
  const glm::vec2 base = MeasureFromAtlas(provider, label.fontId, label.text);
  if (base.x < 0.0f) {
    return base;
  }
  const auto scaleD = static_cast<double>(intScale);
  return {ClampFiniteNonNegativeFloat(static_cast<double>(base.x) * scaleD),
          ClampFiniteNonNegativeFloat(static_cast<double>(base.y) * scaleD)};
}

inline glm::vec2 TryMeasureGlyphAtlas(const AssetManager& assetMgr, const TextLabelComponent& label,
                                      const float effScale, const int effWrap, const bool hasNewline) {
  const AssetManagerGlyphMetricsProvider provider(assetMgr, &label.fontId);
  return TryMeasureGlyphAtlas(provider, label, effScale, effWrap, hasNewline);
}

[[nodiscard]] inline float ResolveEffectiveTextScale(const float uiScale) noexcept {
  return (std::isfinite(uiScale) && uiScale > 0.0f) ? uiScale : 1.0f;
}

[[nodiscard]] inline int ResolveEffectiveWrapWidth(const int labelWrapWidth, const float effScale,
                                                   const int wrapWidthOverride) noexcept {
  if (labelWrapWidth <= 0) return wrapWidthOverride;
  return static_cast<int>(std::lround(std::clamp(static_cast<double>(labelWrapWidth) * static_cast<double>(effScale),
                                                 1.0, static_cast<double>(std::numeric_limits<int>::max()))));
}

inline glm::vec2 MeasureTextLabel(const IGlyphMetricsProvider& provider, const TextLabelComponent& label,
                                  const int wrapWidthOverride = 0, const float uiScale = 1.0f,
                                  TextMeasureCache* cache = nullptr) {
  if (label.text.empty()) return {0.0f, 0.0f};
  const float effScale = ResolveEffectiveTextScale(uiScale);
  const int effWrap = ResolveEffectiveWrapWidth(label.wrapWidth, effScale, wrapWidthOverride);
  const bool hasNewline = label.text.find('\n') != std::string::npos;
  const glm::vec2 atlasSize = TryMeasureGlyphAtlas(provider, label, effScale, effWrap, hasNewline);
  if (atlasSize.x >= 0.0f) {
    return atlasSize;
  }
  TextMeasureCache& resolvedCache = cache != nullptr ? *cache : DefaultTextMeasureCache();
  const glm::vec2 ttfSize = MeasureTtfFontText(provider, label, effScale, hasNewline, effWrap, resolvedCache);
  if (ttfSize.x >= 0.0f) return ttfSize;
  return MeasureFallbackText(label.text, ParseFontPixelSize(label.fontId) * effScale, effWrap);
}

inline glm::vec2 MeasureTextLabel(Registry* registry, const TextLabelComponent& label, const int wrapWidthOverride = 0,
                                  const float uiScale = 1.0f) {
  if (label.text.empty()) return {0.0f, 0.0f};
  const auto* assetMgr = registry != nullptr ? registry->TryGet<AssetManager>() : nullptr;
  if (assetMgr == nullptr) {
    const float effScale = ResolveEffectiveTextScale(uiScale);
    const int effWrap = ResolveEffectiveWrapWidth(label.wrapWidth, effScale, wrapWidthOverride);
    return MeasureFallbackText(label.text, ParseFontPixelSize(label.fontId) * effScale, effWrap);
  }
  const AssetManagerGlyphMetricsProvider provider(*assetMgr, &label.fontId);
  return MeasureTextLabel(provider, label, wrapWidthOverride, uiScale);
}

inline SDL_Rect IntersectRects(const SDL_Rect& a, const SDL_Rect& b) {
  const std::int64_t left = std::max<std::int64_t>(a.x, b.x);
  const std::int64_t top = std::max<std::int64_t>(a.y, b.y);
  const std::int64_t right =
      std::min<std::int64_t>(static_cast<std::int64_t>(a.x) + a.w, static_cast<std::int64_t>(b.x) + b.w);
  const std::int64_t bottom =
      std::min<std::int64_t>(static_cast<std::int64_t>(a.y) + a.h, static_cast<std::int64_t>(b.y) + b.h);
  const std::int64_t w = std::clamp<std::int64_t>(right - left, 0, std::numeric_limits<int>::max());
  const std::int64_t h = std::clamp<std::int64_t>(bottom - top, 0, std::numeric_limits<int>::max());
  return {static_cast<int>(left), static_cast<int>(top), static_cast<int>(w), static_cast<int>(h)};
}

struct ResolvedVisualColors {
  octarine::Color bg{};
  octarine::Color border{};
  octarine::Color text{};
  float borderWidth = -1.0f;
};

struct InteractiveEntityFlags {
  bool isHovered = false;
  bool isPressed = false;
  bool isFocused = false;
  bool isChecked = false;
  bool isDisabled = false;
};

inline octarine::Color ApplyOpacityMod(octarine::Color c, const std::uint8_t opacity) {
  if (opacity == 255) return c;
  c.a = static_cast<std::uint8_t>((static_cast<unsigned int>(c.a) * opacity) / 255u);
  return c;
}

inline void ApplyStylePatch(const UIStylePatch& patch, ResolvedVisualColors& out, std::uint8_t& opacity) {
  if (patch.HasBg()) out.bg = patch.bgColor;
  if (patch.HasBorder()) out.border = patch.borderColor;
  if (patch.HasBorderWidth()) out.borderWidth = static_cast<float>(patch.borderWidth);
  if (patch.HasText()) out.text = patch.textColor;
  if (patch.HasOpacity()) opacity = patch.opacity;
}

// When a widget is checked and hovered/pressed without an explicit :checked:hover or :checked:press
// background override, synthesize a subtle luminance delta on the checked background while still
// honoring any non-background properties (border, text, opacity) from the base :hover/:press rule.
inline constexpr int kCheckedHoverBgDelta = 24;

inline octarine::Color OffsetColorRgb(octarine::Color c, const int delta) noexcept {
  const auto offsetChannel = [delta](const std::uint8_t ch) noexcept -> std::uint8_t {
    return static_cast<std::uint8_t>(std::clamp<std::int64_t>(static_cast<std::int64_t>(ch) + delta, 0, 255));
  };
  c.r = offsetChannel(c.r);
  c.g = offsetChannel(c.g);
  c.b = offsetChannel(c.b);
  return c;
}

inline void ApplyNonBgStylePatch(const UIStylePatch& patch, ResolvedVisualColors& out, std::uint8_t& opacity) {
  if (patch.HasBorder()) out.border = patch.borderColor;
  if (patch.HasBorderWidth()) out.borderWidth = static_cast<float>(patch.borderWidth);
  if (patch.HasText()) out.text = patch.textColor;
  if (patch.HasOpacity()) opacity = patch.opacity;
}

inline void ApplyCheckedVisualState(const UIStyleStateComponent& st, const InteractiveEntityFlags& flags,
                                    ResolvedVisualColors& out, std::uint8_t& opacity) {
  ApplyStylePatch(st.checked, out, opacity);
  if (flags.isFocused) ApplyStylePatch(st.focus, out, opacity);
  if (flags.isHovered) {
    if (st.checkedHover.flags != 0) {
      ApplyStylePatch(st.checkedHover, out, opacity);
    } else {
      ApplyNonBgStylePatch(st.hover, out, opacity);
      out.bg = OffsetColorRgb(out.bg, kCheckedHoverBgDelta);
    }
  }
  if (flags.isPressed) {
    if (st.checkedPress.flags != 0) {
      ApplyStylePatch(st.checkedPress, out, opacity);
    } else if (st.press.flags != 0) {
      ApplyNonBgStylePatch(st.press, out, opacity);
      out.bg = OffsetColorRgb(out.bg, -kCheckedHoverBgDelta);
    }
  }
}

inline InteractiveEntityFlags ReadInteractiveFlags(Registry* registry, const Entity entity, ResolvedVisualColors& out) {
  InteractiveEntityFlags flags{};
  if (registry->HasComponent<UIButtonComponent>(entity)) {
    const auto& btn = registry->GetComponent<UIButtonComponent>(entity);
    flags.isDisabled = !btn.isActive;
    if (btn.isActive) {
      flags.isHovered = btn.isHovered;
      flags.isPressed = btn.isPressed;
      if (flags.isHovered && btn.hasHoverColor) out.bg = btn.hoverColor;
      if (flags.isPressed && btn.hasPressColor) out.bg = btn.pressColor;
    }
  }
  if (registry->HasComponent<UIFocusComponent>(entity)) {
    const auto& foc = registry->GetComponent<UIFocusComponent>(entity);
    flags.isFocused = foc.isFocused;
    flags.isChecked = foc.isChecked;
    if (foc.isInert) {
      flags.isDisabled = foc.isDisabled;
    } else if (foc.isDisabled) {
      flags.isDisabled = true;
    }
  }
  return flags;
}

inline void ApplyUncheckedInteractivePatch(const UIStyleStateComponent& st, const InteractiveEntityFlags& flags,
                                           ResolvedVisualColors& out, std::uint8_t& opacity) {
  if (flags.isFocused) ApplyStylePatch(st.focus, out, opacity);
  if (flags.isHovered) ApplyStylePatch(st.hover, out, opacity);
  if (flags.isPressed) ApplyStylePatch(st.press, out, opacity);
}

inline ResolvedVisualColors ResolveVisualState(Registry* registry, const Entity entity, const octarine::Color& baseBg,
                                               const octarine::Color& baseBorder, const octarine::Color& baseText) {
  ResolvedVisualColors out{baseBg, baseBorder, baseText};
  if (!registry || !registry->IsAlive(entity)) return out;

  const InteractiveEntityFlags flags = ReadInteractiveFlags(registry, entity, out);
  std::uint8_t opacity = 255;
  if (registry->HasComponent<UIStyleStateComponent>(entity)) {
    const auto& st = registry->GetComponent<UIStyleStateComponent>(entity);
    if (flags.isChecked)
      ApplyCheckedVisualState(st, flags, out, opacity);
    else
      ApplyUncheckedInteractivePatch(st, flags, out, opacity);
    if (flags.isDisabled) ApplyStylePatch(st.disabled, out, opacity);
  }
  out.bg = ApplyOpacityMod(out.bg, opacity);
  out.border = ApplyOpacityMod(out.border, opacity);
  out.text = ApplyOpacityMod(out.text, opacity);
  return out;
}

}  // namespace octarine::ui
