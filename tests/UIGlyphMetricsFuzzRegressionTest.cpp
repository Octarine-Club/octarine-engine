// Deterministic regression tests for bugs discovered while decoupling and fuzzing
// UILayoutMetrics via IGlyphMetricsProvider (fuzz_core_math).

#include <cmath>
#include <limits>
#include <string>

#include "Systems/UILayoutMetrics.h"
#include "TestHarness.h"

namespace {

using octarine::test::Check;
using octarine::test::CheckEq;

void TestMeasureFallbackTextNonFiniteNegativeAndOverflow() {
  // Negative, NaN, +Inf, and huge fontSize (or ParseFontPixelSize * effScale overflow)
  // must produce finite, non-negative bounds without returning NaN, Inf, or negative values.
  const glm::vec2 negSz = octarine::ui::MeasureFallbackText("hello\nworld", -16.0F, 0);
  Check(std::isfinite(negSz.x) && std::isfinite(negSz.y) && negSz.x >= 0.0F && negSz.y >= 0.0F,
        "MeasureFallbackText with negative fontSize returns finite non-negative bounds");

  const glm::vec2 nanSz = octarine::ui::MeasureFallbackText("hello", std::numeric_limits<float>::quiet_NaN(), 0);
  Check(std::isfinite(nanSz.x) && std::isfinite(nanSz.y) && nanSz.x >= 0.0F && nanSz.y >= 0.0F,
        "MeasureFallbackText with NaN fontSize returns finite non-negative bounds");

  const glm::vec2 infSz = octarine::ui::MeasureFallbackText("hello", std::numeric_limits<float>::infinity(), 0);
  Check(std::isfinite(infSz.x) && std::isfinite(infSz.y) && infSz.x >= 0.0F && infSz.y >= 0.0F,
        "MeasureFallbackText with +Inf fontSize returns finite non-negative bounds");

  const glm::vec2 hugeSz = octarine::ui::MeasureFallbackText("hello\nworld\nthree\nfour\nfive", 1e38F, 0);
  Check(std::isfinite(hugeSz.x) && std::isfinite(hugeSz.y) && hugeSz.x >= 0.0F && hugeSz.y >= 0.0F,
        "MeasureFallbackText with huge finite fontSize does not overflow to Inf");

  TextLabelComponent lbl{};
  lbl.fontId = "ui-1e38";
  lbl.text = "hello world";
  const glm::vec2 scaledOverflow = octarine::ui::MeasureTextLabel(static_cast<Registry*>(nullptr), lbl, 0, 100.0F);
  Check(std::isfinite(scaledOverflow.x) && std::isfinite(scaledOverflow.y) && scaledOverflow.x >= 0.0F &&
            scaledOverflow.y >= 0.0F,
        "MeasureTextLabel fallback with ParseFontPixelSize * uiScale overflow stays finite");
}

class MockGlyphMetricsProvider final : public octarine::ui::IGlyphMetricsProvider {
 public:
  bool linearScaleMode = false;
  bool hasAtlas = false;
  int atlasLineSkip = 16;
  float glyphAdvance = 8.0F;
  float kerning = 0.0F;
  bool hasBaseFont = false;
  const void* fontHandle = reinterpret_cast<const void*>(0x1000);
  std::uint64_t fontGeneration = 1;
  float baseSizePx = 16.0F;
  bool scaledOk = true;
  int scaledW = 0;
  int scaledH = 0;

  [[nodiscard]] bool IsLinearScaleMode() const noexcept override { return linearScaleMode; }
  [[nodiscard]] bool HasLoadedGlyphAtlas(const std::string& /*fontId*/) const override { return hasAtlas; }
  [[nodiscard]] int AtlasLineSkip(const std::string& /*fontId*/) const override { return atlasLineSkip; }
  [[nodiscard]] bool QueryAtlasGlyph(const std::string& /*fontId*/, const std::uint32_t /*codepoint*/,
                                     octarine::ui::AtlasGlyphMetrics& outGlyph) const override {
    if (!hasAtlas) return false;
    outGlyph.advance = glyphAdvance;
    return true;
  }
  [[nodiscard]] float QueryAtlasKerning(const std::string& /*fontId*/, const std::uint32_t /*prevCodepoint*/,
                                        const std::uint32_t /*codepoint*/) const override {
    return kerning;
  }
  [[nodiscard]] bool QueryBaseFont(const std::string& /*fontId*/,
                                   octarine::ui::FontMetricsIdentity& outIdentity) const override {
    if (!hasBaseFont) return false;
    outIdentity.handle = fontHandle;
    outIdentity.generation = fontGeneration;
    outIdentity.baseSizePx = baseSizePx;
    return true;
  }
  [[nodiscard]] bool MeasureScaledText(const std::string& /*fontId*/, const float /*effScale*/,
                                       const std::string& /*text*/, const bool /*wrapped*/, const int /*wrapWidth*/,
                                       int& outWidth, int& outHeight) const override {
    if (!scaledOk) return false;
    outWidth = scaledW;
    outHeight = scaledH;
    return true;
  }
};

void TestMeasureTtfFontTextRejectsNegativeProviderOutput() {
  MockGlyphMetricsProvider provider;
  provider.hasBaseFont = true;
  provider.scaledW = 24;
  provider.scaledH = -10;

  TextLabelComponent lbl{};
  lbl.fontId = "ui-16";
  lbl.text = "gnome";
  octarine::ui::TextMeasureCache cache(8);

  const glm::vec2 badHeight = octarine::ui::MeasureTtfFontText(provider, lbl, 1.0F, false, 0, cache);
  CheckEq(badHeight.x, -1.0F, "MeasureTtfFontText rejects negative height with sentinel x=-1");
  CheckEq(badHeight.y, -1.0F, "MeasureTtfFontText rejects negative height with sentinel y=-1");
  CheckEq(cache.Size(), static_cast<std::size_t>(0), "MeasureTtfFontText does not cache rejected negative height");

  provider.scaledW = -5;
  provider.scaledH = 16;
  const glm::vec2 badWidth = octarine::ui::MeasureTtfFontText(provider, lbl, 1.0F, false, 0, cache);
  CheckEq(badWidth.x, -1.0F, "MeasureTtfFontText rejects negative width with sentinel x=-1");
  CheckEq(badWidth.y, -1.0F, "MeasureTtfFontText rejects negative width with sentinel y=-1");

  const glm::vec2 cascaded = octarine::ui::MeasureTextLabel(provider, lbl, 0, 1.0F, &cache);
  Check(std::isfinite(cascaded.x) && std::isfinite(cascaded.y) && cascaded.x >= 0.0F && cascaded.y >= 0.0F,
        "MeasureTextLabel falls back cleanly when scaled text returns negative dimensions");
}

void TestMeasureFromAtlasAdversarialAdvanceKerningAndScaleOverflow() {
  MockGlyphMetricsProvider provider;
  provider.hasAtlas = true;
  provider.atlasLineSkip = 16;

  // Non-finite glyph advance must be rejected cleanly with sentinel {-1, -1}.
  provider.glyphAdvance = std::numeric_limits<float>::quiet_NaN();
  provider.kerning = 0.0F;
  const glm::vec2 nanAdv = octarine::ui::MeasureFromAtlas(provider, "atlas-16", "AB");
  CheckEq(nanAdv.x, -1.0F, "MeasureFromAtlas rejects NaN advance with sentinel x=-1");
  CheckEq(nanAdv.y, -1.0F, "MeasureFromAtlas rejects NaN advance with sentinel y=-1");

  // Non-finite kerning must be rejected cleanly with sentinel {-1, -1}.
  provider.glyphAdvance = 8.0F;
  provider.kerning = std::numeric_limits<float>::infinity();
  const glm::vec2 infKern = octarine::ui::MeasureFromAtlas(provider, "atlas-16", "AB");
  CheckEq(infKern.x, -1.0F, "MeasureFromAtlas rejects +Inf kerning with sentinel x=-1");
  CheckEq(infKern.y, -1.0F, "MeasureFromAtlas rejects +Inf kerning with sentinel y=-1");

  // Negative kerning exceeding total advance must clamp to 0 width, never negative.
  provider.glyphAdvance = 4.0F;
  provider.kerning = -50.0F;
  const glm::vec2 negTotal = octarine::ui::MeasureFromAtlas(provider, "atlas-16", "AB");
  Check(std::isfinite(negTotal.x) && negTotal.x == 0.0F && negTotal.y == 16.0F,
        "MeasureFromAtlas clamps negative advance+kerning sum to 0 width");

  // Huge finite advances must not overflow float to +Inf in MeasureFromAtlas or TryMeasureGlyphAtlas.
  provider.glyphAdvance = std::numeric_limits<float>::max() * 0.6F;
  provider.kerning = 0.0F;
  const glm::vec2 hugeAtlas = octarine::ui::MeasureFromAtlas(provider, "atlas-16", "ABC");
  Check(std::isfinite(hugeAtlas.x) && hugeAtlas.x >= 0.0F, "MeasureFromAtlas huge advances do not overflow to +Inf");

  TextLabelComponent lbl{};
  lbl.fontId = "atlas-16";
  lbl.text = "A";
  const glm::vec2 hugeScaled = octarine::ui::TryMeasureGlyphAtlas(provider, lbl, 4.0F, 0, false);
  Check(std::isfinite(hugeScaled.x) && std::isfinite(hugeScaled.y) && hugeScaled.x >= 0.0F && hugeScaled.y >= 0.0F,
        "TryMeasureGlyphAtlas integer scaling does not overflow to +Inf");
}

void TestMeasureTtfFontTextBaseSizeKeyOverflowNoCollision() {
  MockGlyphMetricsProvider provider;
  provider.hasBaseFont = true;
  provider.fontGeneration = 1;
  provider.baseSizePx = 16.0F;
  provider.scaledW = 40;
  provider.scaledH = 16;

  TextLabelComponent lbl{};
  lbl.fontId = "ui-16";
  lbl.text = "scale-wrap";
  octarine::ui::TextMeasureCache cache(8);

  const glm::vec2 m16 = octarine::ui::MeasureTtfFontText(provider, lbl, 1.0F, false, 0, cache);
  CheckEq(m16.x, 40.0F, "Baseline 16px measurement cached");

  // In IEEE-754 float, 42949688.0F * 100.0F rounds to 4294968832.0F = 2^32 + 1536,
  // so unguarded static_cast<int>(std::lround(baseSizePx * 100.0F)) wraps to 1536 and
  // collides directly with a valid 15.36px font in the LRU cache.
  provider.baseSizePx = 15.36F;
  provider.scaledW = 36;
  provider.scaledH = 15;
  const glm::vec2 mSmall = octarine::ui::MeasureTtfFontText(provider, lbl, 1.0F, false, 0, cache);
  CheckEq(mSmall.x, 36.0F, "15.36px measurement cached");

  provider.baseSizePx = 42949688.0F;
  provider.scaledW = 800;
  provider.scaledH = 320;
  const glm::vec2 mHuge = octarine::ui::MeasureTtfFontText(provider, lbl, 1.0F, false, 0, cache);
  CheckEq(mHuge.x, 800.0F, "Huge baseSizePx must not wrap int32 baseSizeKey to collide with 15.36px");

  // Non-finite baseSizePx (NaN, +Inf, -Inf) must not trigger FE_INVALID / UB or collide with valid positive sizes.
  octarine::ui::TextMeasureCache infCache(8);
  provider.baseSizePx = 15.36F;
  provider.scaledW = 36;
  provider.scaledH = 15;
  CheckEq(octarine::ui::MeasureTtfFontText(provider, lbl, 1.0F, false, 0, infCache).x, 36.0F,
          "15.36px cached in fresh cache");

  provider.baseSizePx = std::numeric_limits<float>::infinity();
  provider.scaledW = 900;
  provider.scaledH = 400;
  const glm::vec2 mInf = octarine::ui::MeasureTtfFontText(provider, lbl, 1.0F, false, 0, infCache);
  CheckEq(mInf.x, 900.0F, "+Inf baseSizePx saturates cleanly without colliding with 15.36px");

  provider.baseSizePx = std::numeric_limits<float>::quiet_NaN();
  provider.scaledW = 12;
  provider.scaledH = 12;
  const glm::vec2 mNan = octarine::ui::MeasureTtfFontText(provider, lbl, 1.0F, false, 0, infCache);
  CheckEq(mNan.x, 12.0F, "NaN baseSizePx quantizes cleanly without colliding with +Inf or positive sizes");
  CheckEq(octarine::ui::QuantizeFontBaseSizeKey(16.0F), 1600, "QuantizeFontBaseSizeKey(16.0F) == 1600");
  CheckEq(octarine::ui::QuantizeFontBaseSizeKey(-5.0F), 0, "QuantizeFontBaseSizeKey(-5.0F) == 0");
  CheckEq(octarine::ui::QuantizeFontBaseSizeKey(std::numeric_limits<float>::infinity()), 1000000,
          "QuantizeFontBaseSizeKey(+Inf) saturates to 1000000");
}

void TestGlyphMetricsProviderCacheEvictionAndKerning() {
  MockGlyphMetricsProvider provider;
  provider.hasAtlas = true;
  provider.atlasLineSkip = 18;
  provider.glyphAdvance = 6.5F;
  provider.kerning = -0.5F;

  // 3 codepoints (ASCII + 2-byte UTF-8 + 3-byte UTF-8): 3 * 6.5 + 2 * (-0.5) = 18.5 -> ceil = 19.
  const glm::vec2 utf8Sz = octarine::ui::MeasureFromAtlas(provider, "atlas-18", "A\xC3\xA9\xE2\x98\x83");
  CheckEq(utf8Sz.x, 19.0F, "MeasureFromAtlas applies kerning across valid multi-byte UTF-8 codepoints");
  CheckEq(utf8Sz.y, 18.0F, "MeasureFromAtlas returns provider lineSkip");

  // Malformed UTF-8 (overlong / truncated) is rejected cleanly.
  const glm::vec2 badUtf8 = octarine::ui::MeasureFromAtlas(provider, "atlas-18", "\xC0\xAF");
  CheckEq(badUtf8.x, -1.0F, "MeasureFromAtlas rejects overlong UTF-8");
  CheckEq(badUtf8.y, -1.0F, "MeasureFromAtlas rejects overlong UTF-8 sentinel y=-1");

  // Zero-width glyphs yield {0, lineSkip}, distinct from failure sentinel {-1, -1}.
  provider.glyphAdvance = 0.0F;
  provider.kerning = 0.0F;
  const glm::vec2 zw = octarine::ui::MeasureFromAtlas(provider, "atlas-18", "AB");
  CheckEq(zw.x, 0.0F, "MeasureFromAtlas preserves 0 width for zero-width glyphs");
  CheckEq(zw.y, 18.0F, "MeasureFromAtlas preserves lineSkip for zero-width glyphs");

  // LRU cache eviction and generation invalidation via IGlyphMetricsProvider without SDL3_ttf.
  provider.hasAtlas = false;
  provider.hasBaseFont = true;
  provider.fontGeneration = 1;
  provider.baseSizePx = 16.0F;
  provider.scaledW = 50;
  provider.scaledH = 16;

  octarine::ui::TextMeasureCache cache(2);
  TextLabelComponent lbl{};
  lbl.fontId = "ui-16";
  lbl.text = "a";
  CheckEq(octarine::ui::MeasureTtfFontText(provider, lbl, 1.0F, false, 0, cache).x, 50.0F, "Cache insert #1");
  lbl.text = "b";
  CheckEq(octarine::ui::MeasureTtfFontText(provider, lbl, 1.0F, false, 0, cache).x, 50.0F, "Cache insert #2");
  lbl.text = "c";
  CheckEq(octarine::ui::MeasureTtfFontText(provider, lbl, 1.0F, false, 0, cache).x, 50.0F, "Cache insert #3 evicts #1");
  CheckEq(cache.Size(), static_cast<std::size_t>(2), "TextMeasureCache stays bounded at capacity 2");

  // Generation bump invalidates cached entry for "c".
  provider.fontGeneration = 2;
  provider.scaledW = 100;
  CheckEq(octarine::ui::MeasureTtfFontText(provider, lbl, 1.0F, false, 0, cache).x, 100.0F,
          "Font generation bump invalidates cached TTF measurement");
}

}  // namespace

OCTARINE_TEST_SUITE(UIGlyphMetricsFuzzRegressionTest) {
  TestMeasureFallbackTextNonFiniteNegativeAndOverflow();
  TestMeasureTtfFontTextRejectsNegativeProviderOutput();
  TestMeasureFromAtlasAdversarialAdvanceKerningAndScaleOverflow();
  TestMeasureTtfFontTextBaseSizeKeyOverflowNoCollision();
  TestGlyphMetricsProviderCacheEvictionAndKerning();
  return octarine::test::ReportSummary("UIGlyphMetricsFuzzRegressionTest");
}
