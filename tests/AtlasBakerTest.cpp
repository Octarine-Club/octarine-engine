// SPDX-FileCopyrightText: 2026 Octarine Club
// SPDX-License-Identifier: MIT
#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <cstdint>
#include <filesystem>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "AssetManager/AtlasBaker.h"
#include "AssetManager/GlyphAtlas.h"
#include "General/Utf8Path.h"
#include "TestHarness.h"

namespace {
using octarine::test::Check;
using octarine::test::CheckEq;
namespace fs = std::filesystem;

// Minimal valid TrueType font containing a solid-square glyph at glyph index 1 mapped to 0x20.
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

std::vector<unsigned char> MakeSingleGlyphTestTtf(const std::uint16_t cp) {
  std::vector<unsigned char> buf(std::begin(kMinimalTestTtf), std::end(kMinimalTestTtf));
  constexpr std::size_t kEndCodeOffset = 0x11E;
  constexpr std::size_t kStartCodeOffset = 0x124;
  constexpr std::size_t kIdDeltaOffset = 0x128;
  const auto idDelta = static_cast<std::uint16_t>(1U - cp);
  buf[kEndCodeOffset] = static_cast<unsigned char>((static_cast<unsigned int>(cp) >> 8U) & 0xFFU);
  buf[kEndCodeOffset + 1] = static_cast<unsigned char>(cp & 0xFFU);
  buf[kStartCodeOffset] = static_cast<unsigned char>((static_cast<unsigned int>(cp) >> 8U) & 0xFFU);
  buf[kStartCodeOffset + 1] = static_cast<unsigned char>(cp & 0xFFU);
  buf[kIdDeltaOffset] = static_cast<unsigned char>((static_cast<unsigned int>(idDelta) >> 8U) & 0xFFU);
  buf[kIdDeltaOffset + 1] = static_cast<unsigned char>(idDelta & 0xFFU);
  return buf;
}

struct ScopedTempDir {
  fs::path path;
  explicit ScopedTempDir(const std::string& name) : path(fs::temp_directory_path() / name) {
    std::error_code ec;
    fs::remove_all(path, ec);
    fs::create_directories(path, ec);
  }
  ScopedTempDir(const ScopedTempDir&) = delete;
  ScopedTempDir& operator=(const ScopedTempDir&) = delete;
  ScopedTempDir(ScopedTempDir&&) = delete;
  ScopedTempDir& operator=(ScopedTempDir&&) = delete;
  ~ScopedTempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

struct ScopedTtfInit {
  bool ok = false;
  ScopedTtfInit() : ok(TTF_Init()) {}
  ScopedTtfInit(const ScopedTtfInit&) = delete;
  ScopedTtfInit& operator=(const ScopedTtfInit&) = delete;
  ScopedTtfInit(ScopedTtfInit&&) = delete;
  ScopedTtfInit& operator=(ScopedTtfInit&&) = delete;
  ~ScopedTtfInit() {
    if (ok) {
      TTF_Quit();
    }
  }
};

void TestDefaultAsciiPrintable() {
  const auto cps = AtlasBaker::DefaultAsciiPrintable();
  CheckEq(cps.size(), std::size_t{95}, "DefaultAsciiPrintable returns 95 printable ASCII codepoints");
  CheckEq(cps.front(), std::uint32_t{0x20}, "DefaultAsciiPrintable starts at space (0x20)");
  CheckEq(cps.back(), std::uint32_t{0x7E}, "DefaultAsciiPrintable ends at tilde (0x7E)");
}

void TestBakeErrorPaths(TTF_Font* font, const fs::path& dir) {
  const std::string outPng = octarine::PathToUtf8(dir / "err.png");
  const std::string outLua = octarine::PathToUtf8(dir / "err.lua");

  Check(!AtlasBaker::Bake(nullptr, 16.0F, {'A'}, outPng, outLua), "Bake rejects null font");
  Check(!AtlasBaker::Bake(font, 16.0F, {}, outPng, outLua), "Bake rejects empty codepoint vector");
  Check(!AtlasBaker::Bake(font, 16.0F, {0x10FFFDU}, outPng, outLua), "Bake rejects codepoints absent from font face");

  const std::string badPng = octarine::PathToUtf8(dir / "missing_subdir" / "atlas.png");
  Check(!AtlasBaker::Bake(font, 16.0F, {'A'}, badPng, outLua),
        "Bake returns false when PNG output directory does not exist");

  const fs::path luaAsDir = dir / "lua_dir";
  std::error_code ec;
  fs::create_directories(luaAsDir, ec);
  Check(!AtlasBaker::Bake(font, 16.0F, {'A'}, outPng, octarine::PathToUtf8(luaAsDir)),
        "Bake returns false when Lua metrics output path is a directory");
}

void TestBakeAndGlyphAtlasRoundTrip(const std::vector<unsigned char>& ttfBytes, const fs::path& dir) {
  // Bake 32 copies of 'A' at 64pt (plus an unmapped codepoint that should be skipped cleanly) so
  // shelf-packing wraps across multiple rows past kAtlasWidth (512px) and exercises multi-shelf
  // row-blit compositing.
  SDL_IOStream* io = SDL_IOFromConstMem(ttfBytes.data(), ttfBytes.size());
  TTF_Font* font = io != nullptr ? TTF_OpenFontIO(io, true, 64.0F) : nullptr;
  Check(font != nullptr, "TTF_OpenFontIO opened synthetic TTF at 64pt");
  if (font == nullptr) {
    return;
  }

  std::vector<std::uint32_t> codepoints(32, static_cast<std::uint32_t>('A'));
  codepoints.push_back(0x10FFFDU);  // absent glyph skipped cleanly

  const fs::path pngPath = dir / "atlas_64.png";
  const fs::path luaPath = dir / "atlas_64.lua";
  const bool baked =
      AtlasBaker::Bake(font, 64.0F, codepoints, octarine::PathToUtf8(pngPath), octarine::PathToUtf8(luaPath));
  TTF_CloseFont(font);

  Check(baked, "AtlasBaker::Bake succeeds for multi-row 64pt glyph set");
  std::error_code ec;
  Check(fs::is_regular_file(pngPath, ec) && fs::file_size(pngPath, ec) > 0U, "Baked PNG exists and is non-empty");
  Check(fs::is_regular_file(luaPath, ec) && fs::file_size(luaPath, ec) > 0U,
        "Baked Lua metrics exist and are non-empty");

  GlyphAtlas atlas;
  const bool loaded = atlas.Load(octarine::PathToUtf8(pngPath), octarine::PathToUtf8(luaPath));
  Check(loaded, "GlyphAtlas::Load round-trips baked PNG + Lua metrics");
  Check(atlas.IsLoaded(), "GlyphAtlas reports loaded state");
  CheckEq(atlas.AtlasWidth(), 512, "GlyphAtlas width matches kAtlasWidth (512)");
  Check(atlas.AtlasHeight() > 64, "32x 64pt glyphs wrap onto multiple shelf rows (height > 64)");
  Check(atlas.LineSkip() > 0, "GlyphAtlas preserves positive line_skip");

  const GlyphAtlas::Glyph* glyphA = atlas.Find(static_cast<std::uint32_t>('A'));
  Check(glyphA != nullptr && glyphA->w > 0.0F && glyphA->h > 0.0F && glyphA->advance > 0.0F,
        "Glyph 'A' has positive dimensions and advance");
  if (glyphA != nullptr) {
    Check(glyphA->x >= 0.0F && glyphA->y >= 0.0F && glyphA->x + glyphA->w <= static_cast<float>(atlas.AtlasWidth()) &&
              glyphA->y + glyphA->h <= static_cast<float>(atlas.AtlasHeight()),
          "Glyph 'A' rect fits strictly inside atlas bounds");
  }

  // Verify composited surface contains non-transparent rasterized pixels inside glyph 'A'.
  SDL_Surface* surf = atlas.SourceSurface();
  Check(surf != nullptr, "GlyphAtlas exposes non-null RGBA source surface");
  if (surf != nullptr && glyphA != nullptr) {
    int litPixels = 0;
    const int x0 = static_cast<int>(glyphA->x);
    const int y0 = static_cast<int>(glyphA->y);
    const int x1 = x0 + static_cast<int>(glyphA->w);
    const int y1 = y0 + static_cast<int>(glyphA->h);
    for (int y = y0; y < y1; ++y) {
      for (int x = x0; x < x1; ++x) {
        Uint8 r = 0;
        Uint8 g = 0;
        Uint8 b = 0;
        Uint8 a = 0;
        if (SDL_ReadSurfacePixel(surf, x, y, &r, &g, &b, &a) && a > 0U) {
          ++litPixels;
        }
      }
    }
    Check(litPixels > 0, "Composited glyph 'A' contains non-transparent rasterized pixels");
  }

  // Exercise GlyphAtlas move constructor & move assignment while loaded.
  GlyphAtlas movedCtor(std::move(atlas));
  Check(movedCtor.IsLoaded() && movedCtor.Find(static_cast<std::uint32_t>('A')) != nullptr,
        "GlyphAtlas move constructor transfers surface and glyph table");
  GlyphAtlas movedAssign;
  movedAssign = std::move(movedCtor);
  Check(movedAssign.IsLoaded() && movedAssign.Find(static_cast<std::uint32_t>('A')) != nullptr,
        "GlyphAtlas move assignment transfers surface and glyph table");
  Check(movedAssign.Find(0x10FFFDU) == nullptr, "GlyphAtlas::Find returns nullptr for unbaked codepoint");
}

void TestGlyphAtlasLoadErrorPaths() {
  GlyphAtlas atlas;
  const char dummyLua[] = "return { glyphs = {} }";
  const char badPng[] = "not_a_png_payload";

  // Null PNG or Lua IO stream closes the non-null peer and fails cleanly.
  SDL_IOStream* luaOnly = SDL_IOFromConstMem(dummyLua, sizeof(dummyLua) - 1U);
  Check(!atlas.Load(nullptr, luaOnly, "null.png", "dummy.lua"), "GlyphAtlas::Load rejects null pngIo");

  SDL_IOStream* pngOnly = SDL_IOFromConstMem(badPng, sizeof(badPng) - 1U);
  Check(!atlas.Load(pngOnly, nullptr, "bad.png", "null.lua"), "GlyphAtlas::Load rejects null luaIo");

  // 0-byte PNG fails cleanly.
  SDL_IOStream* emptyPngIo = SDL_IOFromConstMem(badPng, 0U);
  SDL_IOStream* luaIo1 = SDL_IOFromConstMem(dummyLua, sizeof(dummyLua) - 1U);
  Check(!atlas.Load(emptyPngIo, luaIo1, "empty.png", "dummy.lua"), "GlyphAtlas::Load rejects empty PNG");

  // Corrupt PNG fails stbi_load_from_memory cleanly.
  SDL_IOStream* badPngIo = SDL_IOFromConstMem(badPng, sizeof(badPng) - 1U);
  SDL_IOStream* luaIo2 = SDL_IOFromConstMem(dummyLua, sizeof(dummyLua) - 1U);
  Check(!atlas.Load(badPngIo, luaIo2, "corrupt.png", "dummy.lua"), "GlyphAtlas::Load rejects corrupt PNG bytes");
}

}  // namespace

OCTARINE_TEST_SUITE(AtlasBakerTest) {
  TestDefaultAsciiPrintable();

  const ScopedTtfInit ttf;
  Check(ttf.ok, "TTF_Init succeeded for AtlasBakerTest");
  if (!ttf.ok) {
    return octarine::test::ReportSummary("AtlasBakerTest");
  }

  const ScopedTempDir tmp("octarine_atlas_baker_test");
  const auto ttfBytes = MakeSingleGlyphTestTtf(static_cast<std::uint16_t>('A'));

  SDL_IOStream* io16 = SDL_IOFromConstMem(ttfBytes.data(), ttfBytes.size());
  TTF_Font* font16 = io16 != nullptr ? TTF_OpenFontIO(io16, true, 16.0F) : nullptr;
  Check(font16 != nullptr, "TTF_OpenFontIO opened synthetic TTF at 16pt");
  if (font16 != nullptr) {
    TestBakeErrorPaths(font16, tmp.path);
    TTF_CloseFont(font16);
  }

  TestBakeAndGlyphAtlasRoundTrip(ttfBytes, tmp.path);
  TestGlyphAtlasLoadErrorPaths();

  return octarine::test::ReportSummary("AtlasBakerTest");
}
