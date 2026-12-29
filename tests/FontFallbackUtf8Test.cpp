#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "AssetManager/AssetManager.h"
#include "AssetManager/AtlasBaker.h"
#include "AssetManager/FontStore.h"
#include "Components/CameraComponents.h"
#include "Components/TextLabelComponent.h"
#include "Components/UIRectComponent.h"
#include "ECS/Registry.h"
#include "Engine/EngineContext.h"
#include "Game/Game.h"
#include "Game/GameConfig.h"
#include "General/Logger.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/Modules/UIModuleLuaBinding.h"
#include "Renderer/RenderQueue.h"
#include "Systems/RenderTextSystem.h"
#include "Systems/UIButtonSystem.h"
#include "Systems/UILayoutMetrics.h"
#include "TestHarness.h"
#include "UI/UIPreviewer.h"
#include "UI/UIRuntime.h"
#include "stb/stb_image_write.h"

using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

constexpr unsigned char kMinimalTestTtf[] = {
    0x00, 0x01, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x80, 0x00, 0x03, 0x00, 0x20, 0x4F, 0x53, 0x2F, 0x32, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xAC, 0x00, 0x00, 0x00, 0x56, 0x63, 0x6D, 0x61, 0x70, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x04, 0x00, 0x00, 0x00, 0x2C, 0x67, 0x6C, 0x79, 0x66, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x30, 0x00,
    0x00, 0x00, 0x22, 0x68, 0x65, 0x61, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x54, 0x00, 0x00, 0x00, 0x36,
    0x68, 0x68, 0x65, 0x61, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x8C, 0x00, 0x00, 0x00, 0x24, 0x68, 0x6D, 0x74,
    0x78, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0xB0, 0x00, 0x00, 0x00, 0x06, 0x6C, 0x6F, 0x63, 0x61, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x01, 0xB8, 0x00, 0x00, 0x00, 0x06, 0x6D, 0x61, 0x78, 0x70, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x01, 0xC0, 0x00, 0x00, 0x00, 0x20, 0x6E, 0x61, 0x6D, 0x65, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0xE0,
    0x00, 0x00, 0x00, 0x06, 0x70, 0x6F, 0x73, 0x74, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0xE8, 0x00, 0x00, 0x00,
    0x20, 0x00, 0x01, 0x02, 0x58, 0x01, 0x90, 0x00, 0x05, 0x00, 0x00, 0x01, 0xF4, 0x01, 0xF4, 0x00, 0x00, 0x00, 0x64,
    0x01, 0xF4, 0x01, 0xF4, 0x00, 0x00, 0x01, 0x2C, 0x00, 0x32, 0x00, 0xFA, 0x00, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x54, 0x45, 0x53, 0x54, 0x00, 0x40, 0x00, 0x20, 0x00, 0x7E, 0x03, 0x20, 0xFF, 0x38, 0x00, 0x00, 0x03,
    0x20, 0x00, 0xC8, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x03,
    0x00, 0x01, 0x00, 0x00, 0x00, 0x0C, 0x00, 0x04, 0x00, 0x20, 0x00, 0x00, 0x00, 0x04, 0x00, 0x04, 0x00, 0x01, 0x00,
    0x00, 0x00, 0x7E, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x20, 0xFF, 0xFF, 0xFF, 0xE1, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x01, 0x00, 0x32, 0x00, 0x00, 0x02, 0x26, 0x02, 0xBC, 0x00, 0x03, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x00,
    0x32, 0x01, 0xF4, 0x00, 0x00, 0xFE, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x02, 0xBC, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x5F, 0x0F, 0x3C, 0xF5, 0x00, 0x0B, 0x03, 0xE8, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x32, 0x00, 0x00,
    0x02, 0x26, 0x02, 0xBC, 0x00, 0x00, 0x00, 0x08, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00,
    0x00, 0x03, 0x20, 0xFF, 0x38, 0x00, 0x00, 0x02, 0x58, 0x00, 0x32, 0x00, 0x00, 0x02, 0x26, 0x00, 0x01, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x58, 0x00, 0x32, 0x00,
    0x32, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x11, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x04,
    0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xFF, 0xCE, 0x00, 0x32, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

// Patches the format-4 cmap segment in a copy of kMinimalTestTtf to cover [startCp..endCp].
std::vector<unsigned char> MakeUnicodeRangeTestTtf(const std::uint16_t startCp, const std::uint16_t endCp) {
  std::vector<unsigned char> buf(std::begin(kMinimalTestTtf), std::end(kMinimalTestTtf));
  constexpr std::size_t kEndCodeOffset = 0x11E;
  constexpr std::size_t kStartCodeOffset = 0x124;
  constexpr std::size_t kIdDeltaOffset = 0x128;
  const auto idDelta = static_cast<std::uint16_t>(1u - startCp);
  buf[kEndCodeOffset] = static_cast<unsigned char>((static_cast<unsigned int>(endCp) >> 8U) & 0xFFU);
  buf[kEndCodeOffset + 1] = static_cast<unsigned char>(endCp & 0xFFU);
  buf[kStartCodeOffset] = static_cast<unsigned char>((static_cast<unsigned int>(startCp) >> 8U) & 0xFFU);
  buf[kStartCodeOffset + 1] = static_cast<unsigned char>(startCp & 0xFFU);
  buf[kIdDeltaOffset] = static_cast<unsigned char>((static_cast<unsigned int>(idDelta) >> 8U) & 0xFFU);
  buf[kIdDeltaOffset + 1] = static_cast<unsigned char>(idDelta & 0xFFU);
  return buf;
}

std::vector<std::uint32_t> DecodeAllCodepoints(const std::string_view text, bool& outValid) {
  std::vector<std::uint32_t> cps;
  std::size_t idx = 0;
  outValid = true;
  while (idx < text.size()) {
    std::uint32_t cp = 0;
    if (!octarine::ui::DecodeNextUtf8Codepoint(text, idx, cp)) {
      outValid = false;
      break;
    }
    cps.push_back(cp);
  }
  return cps;
}

void TestUtf8CodepointDecoder() {
  std::cout << "[utf8] DecodeNextUtf8Codepoint decodes ASCII, Latin, Cyrillic, CJK, SMP, and rejects invalid bytes\n";
  bool valid = false;

  const auto ascii = DecodeAllCodepoints("Hello", valid);
  Check(valid && ascii.size() == 5 && ascii[0] == 'H' && ascii[4] == 'o', "ASCII decodes 1:1");

  // "Héllo" = H (0x48), é (0x00E9), l, l, o
  const auto latin = DecodeAllCodepoints("H\xC3\xA9llo", valid);
  Check(valid && latin.size() == 5 && latin[1] == 0x00E9u, "Accented Latin 'Héllo' decodes U+00E9 (not 0xC3+0xA9)");

  // "Привет" = U+041F, U+0440, U+0438, U+0432, U+0435, U+0442
  const auto cyrillic = DecodeAllCodepoints("\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82", valid);
  Check(valid && cyrillic.size() == 6 && cyrillic[0] == 0x041Fu && cyrillic[5] == 0x0442u,
        "Cyrillic 'Привет' decodes 6 codepoints");

  // "墓守" = U+5893, U+5B88
  const auto cjk = DecodeAllCodepoints("\xE5\xA2\x93\xE5\xAE\x88", valid);
  Check(valid && cjk.size() == 2 && cjk[0] == 0x5893u && cjk[1] == 0x5B88u, "CJK '墓守' decodes 2 codepoints");

  // Mixed ASCII + CJK: "HP: 墓守"
  const auto mixed = DecodeAllCodepoints("HP: \xE5\xA2\x93\xE5\xAE\x88", valid);
  Check(valid && mixed.size() == 6 && mixed[0] == 'H' && mixed[4] == 0x5893u && mixed[5] == 0x5B88u,
        "Mixed ASCII + CJK decodes 6 codepoints");

  // 4-byte SMP U+1F480 (skull)
  const auto smp = DecodeAllCodepoints("\xF0\x9F\x92\x80", valid);
  Check(valid && smp.size() == 1 && smp[0] == 0x1F480u, "4-byte UTF-8 U+1F480 decodes cleanly");

  // Invalid sequences must fail cleanly
  DecodeAllCodepoints("\x80", valid);
  Check(!valid, "Stray continuation byte 0x80 rejected");
  DecodeAllCodepoints("\xC3", valid);
  Check(!valid, "Truncated 2-byte sequence rejected");
  DecodeAllCodepoints("\xC0\xAF", valid);
  Check(!valid, "Overlong 2-byte sequence rejected");
  DecodeAllCodepoints("\xED\xA0\x80", valid);
  Check(!valid, "UTF-16 surrogate U+D800 rejected");
  DecodeAllCodepoints("\xF4\x90\x80\x80", valid);
  Check(!valid, "Out-of-range > U+10FFFF rejected");
}

void TestPseudoLocalizeHelper() {
  std::cout << "[pseudo-loc] PseudoLocalize expands text ~35%, accents ASCII, and preserves {placeholders}\n";
  CheckEq(octarine::ui::PseudoLocalize(""), std::string{}, "Empty string remains empty");

  const std::string word = octarine::ui::PseudoLocalize("Word");
  Check(word.starts_with("[!! ") && word.ends_with(" !!]"), "PseudoLocalize wraps output in [!! ... !!]");
  Check(word.find("Word") == std::string::npos, "PseudoLocalize accents ASCII letters");
  bool validUtf8 = false;
  const auto wordCps = DecodeAllCodepoints(word, validUtf8);
  Check(validUtf8 && wordCps.size() >= 12, "PseudoLocalize produces valid UTF-8 with expanded length");

  const std::string templ = octarine::ui::PseudoLocalize("Wave {wave}: {count} raised");
  Check(templ.find("{wave}") != std::string::npos, "PseudoLocalize preserves {wave} placeholder verbatim");
  Check(templ.find("{count}") != std::string::npos, "PseudoLocalize preserves {count} placeholder verbatim");

  const std::string sentence = "The pale ferry crosses the dark river silently";
  const std::string pseudoSentence = octarine::ui::PseudoLocalize(sentence);
  const auto sentenceCps = DecodeAllCodepoints(pseudoSentence, validUtf8);
  Check(validUtf8, "PseudoLocalize sentence is valid UTF-8");
  const auto minExpanded = static_cast<std::size_t>(std::ceil(static_cast<double>(sentence.size()) * 1.35));
  Check(sentenceCps.size() >= minExpanded, "Long sentence expands by at least 35% in codepoint length");
}

void TestGlyphAtlasUtf8AndScaledFallback(SDL_Renderer* sdlRenderer) {
  std::cout << "[atlas+fallback] UTF-8 GlyphAtlas fallback, zero mojibake, scaled TTF_AddFallbackFont, and teardown\n";

  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "octarine_font_fallback_utf8_test";
  std::error_code ec;
  std::filesystem::remove_all(tmpDir, ec);
  std::filesystem::create_directories(tmpDir / "assets" / "atlases", ec);

  // Write base ASCII font + synthetic atlas that ALSO includes 0x00C3 ('Ã') and 0x00A9 ('©')
  // (the raw UTF-8 bytes of 'é' = 0xC3 0xA9) to verify MeasureFromAtlas/ComposeFromAtlas NEVER
  // misinterpret multi-byte UTF-8 as raw Latin-1 bytes (mojibake).
  {
    std::ofstream ttfOut((tmpDir / "base.ttf").string(), std::ios::binary);
    ttfOut.write(reinterpret_cast<const char*>(kMinimalTestTtf), sizeof(kMinimalTestTtf));
  }
  {
    std::vector<unsigned char> pixels(std::size_t{8} * 8U * 4U, 255);
    Check(stbi_write_png((tmpDir / "assets" / "atlases" / "base-16.atlas.png").string().c_str(), 8, 8, 4, pixels.data(),
                         32) != 0,
          "synthetic atlas PNG written");
  }
  {
    std::ofstream luaOut((tmpDir / "assets" / "atlases" / "base-16.atlas.lua").string());
    luaOut << "return {\n"
           << "  size = 16,\n  atlas_width = 8,\n  atlas_height = 8,\n  line_skip = 16,\n"
           << "  glyphs = {\n";
    for (int cp = 32; cp <= 126; ++cp) {
      const float adv = (cp == 'B') ? 8.0f : 7.0f;
      luaOut << "    [" << cp << "] = { x=0, y=0, w=6, h=8, advance=" << adv << ", minx=0, miny=0 },\n";
    }
    // Deliberately include 0xC3 and 0xA9 (raw bytes of 'é') but NOT 0xE9 ('é'):
    luaOut << "    [195] = { x=0, y=0, w=6, h=8, advance=11, minx=0, miny=0 },\n";
    luaOut << "    [169] = { x=0, y=0, w=6, h=8, advance=11, minx=0, miny=0 },\n";
    luaOut << "  },\n}\n";
  }
  {
    std::ofstream iniOut((tmpDir / "config.ini").string());
    iniOut << "Title=FontFallbackUtf8Test\nStartupScript=main.lua\n";
  }

  // Fallback fonts covering accented Latin (U+00E9), Cyrillic (U+041F), and CJK (U+5893).
  const auto fbLatinBytes = MakeUnicodeRangeTestTtf(0x00E9u, 0x00E9u);
  const auto fbCyrillicBytes = MakeUnicodeRangeTestTtf(0x041Fu, 0x041Fu);
  const auto fbCjkBytes = MakeUnicodeRangeTestTtf(0x5893u, 0x5893u);

  {
    Registry registry;
    auto& cfg = registry.Set<GameConfig>(GameConfig{});
    Check(cfg.LoadConfigFromFile(tmpDir.string()), "LoadConfigFromFile sets temp asset path");
    cfg.SetBaseWidth(1280);
    cfg.SetBaseHeight(720);
    cfg.windowWidth = 1280;
    cfg.windowHeight = 720;

    CameraComponent cam;
    cam.viewport = {0.0f, 0.0f, 1280.0f, 720.0f};
    registry.Set<CameraComponent>(cam);
    registry.Set<RenderQueue>(RenderQueue(256));

    auto& am = registry.Set<AssetManager>(AssetManager{});
    am.LoadGameConfig(cfg);
    am.SetDefaultScaleMode("pixelart");
    am.AddFont("base-16", "base.ttf", 16.0f);
    am.AddFontFromMemory("fb-latin-16", fbLatinBytes.data(), fbLatinBytes.size(), 16.0f);
    am.AddFontFromMemory("fb-cyrillic-16", fbCyrillicBytes.data(), fbCyrillicBytes.size(), 16.0f);
    am.AddFontFromMemory("fb-cjk-16", fbCjkBytes.data(), fbCjkBytes.size(), 16.0f);

    Check(am.GetFont("base-16") != nullptr, "Base font loaded");
    Check(am.GetGlyphAtlas("base-16") != nullptr, "Base GlyphAtlas sidecar loaded");
    Check(am.GetFont("fb-latin-16") != nullptr && am.GetFont("fb-cyrillic-16") != nullptr &&
              am.GetFont("fb-cjk-16") != nullptr,
          "Fallback fonts loaded");

    // Verify GlyphAtlas rejects 'é' (U+00E9) even though raw bytes 0xC3 and 0xA9 are in the atlas.
    const GlyphAtlas* atlas = am.GetGlyphAtlas("base-16");
    const glm::vec2 mojibakeCheck = octarine::ui::MeasureFromAtlas(*atlas, "H\xC3\xA9llo");
    Check(mojibakeCheck.x < 0.0f, "MeasureFromAtlas rejects 'Héllo' (U+00E9 absent) instead of mojibake 0xC3+0xA9");
    const glm::vec2 asciiCheck = octarine::ui::MeasureFromAtlas(*atlas, "AB");
    CheckEq(asciiCheck.x, 15.0f, "MeasureFromAtlas preserves ASCII fast-path (7+8=15)");

    // Pre-create a 1.5x scaled copy BEFORE attaching fallbacks to test retroactive propagation too.
    TTF_Font* preScaled15 = am.GetFontScaled("base-16", 1.5f);
    Check(preScaled15 != nullptr, "Pre-cached 1.5x scaled base font created");
    Check(!TTF_FontHasGlyph(am.GetFont("base-16"), 0x5893u), "Base font lacks CJK U+5893 before fallback");
    Check(!TTF_FontHasGlyph(preScaled15, 0x5893u), "1.5x scaled base font lacks CJK U+5893 before fallback");

    // Register fallback chain and validate guardrails.
    Check(!am.AddFallbackFont("base-16", "base-16"), "Self-fallback rejected");
    Check(!am.AddFallbackFont("base-16", "missing-font"), "Missing fallback font rejected");
    const std::uint64_t genBefore = am.FontGeneration();
    Check(am.AddFallbackFont("base-16", "fb-latin-16"), "Attach fb-latin-16 fallback");
    Check(am.AddFallbackFont("base-16", "fb-cyrillic-16"), "Attach fb-cyrillic-16 fallback");
    Check(am.AddFallbackFont("base-16", "fb-cjk-16"), "Attach fb-cjk-16 fallback");
    Check(am.AddFallbackFont("base-16", "fb-cjk-16"), "Duplicate AddFallbackFont is idempotent");
    Check(!am.AddFallbackFont("fb-cjk-16", "base-16"), "Direct fallback cycle rejected");
    Check(am.FontGeneration() > genBefore, "AddFallbackFont bumps FontGeneration");

    const auto fbIds = am.GetFallbackFontIds("base-16");
    CheckEq(fbIds.size(), static_cast<std::size_t>(3), "3 ordered fallbacks recorded");
    if (fbIds.size() == 3) {
      CheckEq(fbIds[0], std::string("fb-latin-16"), "Fallback order[0] preserved");
      CheckEq(fbIds[1], std::string("fb-cyrillic-16"), "Fallback order[1] preserved");
      CheckEq(fbIds[2], std::string("fb-cjk-16"), "Fallback order[2] preserved");
    }

    // Verify scaled fallback propagation at 1.0x, 1.5x (retroactive), and 2.0x (newly created).
    TTF_Font* font10 = am.GetFontScaled("base-16", 1.0f);
    TTF_Font* font15 = am.GetFontScaled("base-16", 1.5f);
    TTF_Font* font20 = am.GetFontScaled("base-16", 2.0f);
    Check(font15 == preScaled15, "1.5x scaled handle reused from cache");
    for (const auto& [label, f] :
         std::array<std::pair<const char*, TTF_Font*>, 3>{{{"1.0x", font10}, {"1.5x", font15}, {"2.0x", font20}}}) {
      Check(f != nullptr && TTF_FontHasGlyph(f, 0x00E9u),
            std::string(label) + " scaled base resolves accented Latin U+00E9 via fallback");
      Check(f != nullptr && TTF_FontHasGlyph(f, 0x041Fu),
            std::string(label) + " scaled base resolves Cyrillic U+041F via fallback");
      Check(f != nullptr && TTF_FontHasGlyph(f, 0x5893u),
            std::string(label) + " scaled base resolves CJK U+5893 via fallback");
    }

    // Multi-byte UTF-8 measurement + rendering parity at 1.0x, 1.5x, and 2.0x UI scale.
    EngineContext ctx;
    ctx.sdlRenderer = sdlRenderer;
    ctx.sceneRenderScale = 1.0f;
    registry.Set<EngineContext>(ctx);
    registry.RegisterSystem<TextLabelComponent>(RenderTextSystem());

    const std::array<std::pair<const char*, std::string>, 5> samples = {{
        {"ASCII", "AB"},
        {"Accented Latin", "H\xC3\xA9llo"},
        {"Cyrillic", "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82"},
        {"CJK", "\xE5\xA2\x93\xE5\xAE\x88"},
        {"Mixed ASCII+CJK", "HP: \xE5\xA2\x93\xE5\xAE\x88"},
    }};

    for (const float uiScale : {1.0f, 1.5f, 2.0f}) {
      cfg.GetEngineOptions().uiScale = uiScale;
      cfg.GetEngineOptions().uiScaleMode = UiScaleMode::Fractional;

      for (const auto& [name, text] : samples) {
        TextLabelComponent lbl{{0.0f, 0.0f}, 1, text, "base-16"};
        const glm::vec2 measured = octarine::ui::MeasureTextLabel(&registry, lbl, 0, uiScale);
        Check(measured.x > 0.0f && measured.y > 0.0f,
              std::string(name) + " at " + std::to_string(uiScale) + "x measures positive bounds");

        registry.Get<RenderQueue>().Clear();
        const Entity ent = registry.CreateEntityWithBundle(UIRectComponent{10.0f, 10.0f, 400.0f, 80.0f, 1}, lbl);
        registry.Update(0.016f);

        const auto& rq = registry.Get<RenderQueue>();
        CheckEq(rq.Size(), static_cast<std::size_t>(1),
                std::string(name) + " at " + std::to_string(uiScale) + "x emits 1 TextCommand");
        if (rq.Size() == 1) {
          const auto& cmd = rq.begin()->payload.text;
          CheckEq(cmd.destRect.w, measured.x,
                  std::string(name) + " at " + std::to_string(uiScale) + "x rendered width matches measurement");
          CheckEq(cmd.destRect.h, measured.y,
                  std::string(name) + " at " + std::to_string(uiScale) + "x rendered height matches measurement");
          if (std::string(name) == "ASCII" && uiScale == 2.0f) {
            float texW = 0.0f;
            float texH = 0.0f;
            SDL_GetTextureSize(cmd.texture, &texW, &texH);
            CheckEq(texW, 15.0f, "ASCII at 2.0x pixelart stays on 1x GlyphAtlas fast-path");
          }
        }
        registry.BlamEntity(ent);
      }
    }

    // Verify monotonic scaling of CJK measurement across 1.0x -> 1.5x -> 2.0x.
    TextLabelComponent cjkLbl{{0.0f, 0.0f}, 1, "\xE5\xA2\x93\xE5\xAE\x88", "base-16"};
    const glm::vec2 cjk10 = octarine::ui::MeasureTextLabel(&registry, cjkLbl, 0, 1.0f);
    const glm::vec2 cjk15 = octarine::ui::MeasureTextLabel(&registry, cjkLbl, 0, 1.5f);
    const glm::vec2 cjk20 = octarine::ui::MeasureTextLabel(&registry, cjkLbl, 0, 2.0f);
    Check(cjk20.x > cjk15.x && cjk15.x > cjk10.x, "CJK fallback width scales monotonically 1.0x < 1.5x < 2.0x");

    // Verify RemoveFallbackFont / ClearFallbackFonts and clean teardown (no UAF on ClearAssets/destructor).
    Check(am.RemoveFallbackFont("base-16", "fb-cjk-16"), "RemoveFallbackFont detaches fb-cjk-16");
    Check(!TTF_FontHasGlyph(am.GetFont("base-16"), 0x5893u), "Base font no longer resolves CJK after remove");
    Check(!TTF_FontHasGlyph(am.GetFontScaled("base-16", 2.0f), 0x5893u),
          "2.0x scaled base font no longer resolves CJK after remove");

    am.ClearFallbackFonts("base-16");
    Check(am.GetFallbackFontIds("base-16").empty(), "ClearFallbackFonts empties fallback list");

    // Re-attach fallbacks and exercise ClearAssets() teardown order (TTF_ClearFallbackFonts before TTF_CloseFont).
    Check(am.AddFallbackFont("base-16", "fb-cjk-16"), "Re-attach fb-cjk-16 before teardown");
    Check(am.GetFontScaled("base-16", 1.5f) != nullptr, "Ensure scaled copy alive before ClearAssets");
    am.ClearAssets();
    Check(am.GetFont("base-16") == nullptr, "ClearAssets tore down base + scaled + fallback fonts cleanly");
  }

  std::filesystem::remove_all(tmpDir, ec);
}

class MinimalLuaBindingHost : public LuaBindingContext {
 public:
  explicit MinimalLuaBindingHost(Registry* reg) : registry_(reg) {}

  [[nodiscard]] Registry* GetRegistry() const override { return registry_; }
  [[nodiscard]] SDL_Renderer* GetRenderer() const override { return nullptr; }
  [[nodiscard]] EngineContext& GetContext() override { return context_; }
  void LoadScene(const std::string& /*scenePath*/) override {}
  void ReloadScene() override {}
  void StopScene() override {}
  void TrackSceneAssets(const std::vector<std::string>& /*assetIds*/) override {}
  [[nodiscard]] bool IsBakeMode() const override { return false; }
  void RecordBakeValidationFailures(int /*failures*/) override {}
  [[nodiscard]] std::string GetProjectPath() const override { return "."; }
  std::string GetSaveDataPath() override { return "."; }
  void RequestQuit() override {}

 private:
  Registry* registry_{nullptr};
  EngineContext context_{};
};

void TestLuaBindingsAndPreviewPseudoLoc() {
  std::cout << "[font-utf8] Lua UIModule bindings, --ui-pseudo-loc CLI flag, and UIPreviewer pseudo-loc\n";

  // 1. CLI flag parsing for --ui-pseudo-loc
  Game::UiPreviewCliOptions cliOpts{};
  bool consumedNext = true;
  bool parseError = true;
  Check(Game::TryConsumeUiPreviewFlag("--ui-pseudo-loc", "", false, cliOpts, consumedNext, parseError),
        "--ui-pseudo-loc recognized by TryConsumeUiPreviewFlag");
  Check(!consumedNext && !parseError && cliOpts.pseudoLoc, "--ui-pseudo-loc sets pseudoLoc without consuming next arg");

  // 2. Lua ui.* bindings for fallback fonts, pseudo_localize, text input, and dropdowns
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table, sol::lib::string, sol::lib::math);
  Registry registry;
  registry.Set<AssetManager>(AssetManager{});
  registry.Set<UIButtonSystem>(UIButtonSystem{});
  MinimalLuaBindingHost bindCtx(&registry);
  LuaModuleBinding<UIModule>::install(lua, bindCtx);

  const std::string pseudoLua = lua["ui"]["pseudo_localize"]("Hello");
  Check(pseudoLua.starts_with("[!! "), "ui.pseudo_localize returns bracketed pseudo-localized text");
  Check(!lua["ui"]["is_text_input_active"]().get<bool>(), "ui.is_text_input_active returns false when idle");
  lua["ui"]["blur_text_input"]();
  lua["ui"]["close_dropdowns"]();
  Check(!lua["ui"]["add_fallback_font"]("missing-base", "missing-fb").get<bool>(),
        "ui.add_fallback_font returns false for unloaded font IDs");
  Check(!lua["ui"]["remove_fallback_font"]("missing-base", "missing-fb").get<bool>(),
        "ui.remove_fallback_font returns false for unloaded font IDs");
  lua["ui"]["clear_fallback_fonts"]("missing-base");

  // 3. UIPreviewer pseudo-loc tree pass on inline OXML mount
  UIPreviewer previewer(&registry);
  previewer.SetPseudoLoc(true);
  Check(previewer.IsPseudoLoc(), "UIPreviewer::SetPseudoLoc(true) enables pseudo-loc");
  const std::string oxml = R"(<Canvas><Label ref="lbl" text="Start Expedition" /></Canvas>)";
  Check(previewer.MountInlineXml(oxml, ""), "UIPreviewer mounts inline OXML with pseudo-loc enabled");
  const Entity root = previewer.ActiveRootEntity();
  bool foundPseudoLabel = false;
  std::vector<Entity> stack{root};
  while (!stack.empty()) {
    const Entity cur = stack.back();
    stack.pop_back();
    if (!registry.IsAlive(cur)) continue;
    if (registry.HasComponent<TextLabelComponent>(cur)) {
      if (registry.GetComponent<TextLabelComponent>(cur).text.starts_with("[!! ")) {
        foundPseudoLabel = true;
      }
    }
    registry.ForEachChild(cur, [&stack](const Entity child) { stack.push_back(child); });
  }
  Check(foundPseudoLabel, "UIPreviewer pseudo-loc transforms mounted TextLabelComponent text");
  previewer.SetBackdropMode(PreviewBackdropMode::DarkSlate);
  previewer.SetIsolatedMode(true, false);
  previewer.UnmountPreview();
}

}  // namespace

OCTARINE_TEST_SUITE(FontFallbackUtf8Test) {
  Logger::Init();
  SDL_Init(0);
  TTF_Init();

  TestUtf8CodepointDecoder();
  TestPseudoLocalizeHelper();
  TestLuaBindingsAndPreviewPseudoLoc();

  SDL_Surface* surface = SDL_CreateSurface(128, 128, SDL_PIXELFORMAT_RGBA32);
  SDL_Renderer* sdlRenderer = surface != nullptr ? SDL_CreateSoftwareRenderer(surface) : nullptr;
  Check(sdlRenderer != nullptr, "software SDL_Renderer created headlessly");
  if (sdlRenderer != nullptr) {
    TestGlyphAtlasUtf8AndScaledFallback(sdlRenderer);
    SDL_DestroyRenderer(sdlRenderer);
  }
  if (surface != nullptr) {
    SDL_DestroySurface(surface);
  }

  return octarine::test::ReportSummary("FontFallbackUtf8Test");
}
