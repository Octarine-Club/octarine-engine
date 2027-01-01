#include "AssetManager/AtlasBaker.h"

#include <algorithm>
#include <cstring>
#include <fstream>

#include "General/Logger.h"

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wunused-function"
#elif defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb/stb_image_write.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace {
constexpr int kAtlasWidth = 512;
constexpr int kPad = 1;  // 1px gutter between glyphs — keeps bilinear samples from bleeding.
constexpr SDL_Color kWhite{255, 255, 255, 255};

struct StagedGlyph {
  std::uint32_t cp;
  SDL_Surface* surface;
  int minx, miny, advance, w, h;
  int atlasX{0};
  int atlasY{0};
};

void DestroyStagedSurfaces(std::vector<StagedGlyph>& staged) {
  for (auto& g : staged) {
    SDL_DestroySurface(g.surface);
  }
}

std::vector<StagedGlyph> StageGlyphs(TTF_Font* font, const std::vector<std::uint32_t>& codepoints) {
  std::vector<StagedGlyph> staged;
  staged.reserve(codepoints.size());
  for (const std::uint32_t cp : codepoints) {
    if (!TTF_FontHasGlyph(font, cp)) {
      // Glyph not in the face; skip rather than baking a .notdef box so runtime lookup hits TTF fallback.
      continue;
    }
    int minx = 0, maxx = 0, miny = 0, maxy = 0, advance = 0;
    if (!TTF_GetGlyphMetrics(font, cp, &minx, &maxx, &miny, &maxy, &advance)) {
      continue;
    }
    SDL_Surface* surf = TTF_RenderGlyph_Blended(font, cp, kWhite);
    if (surf == nullptr) {
      continue;
    }
    staged.push_back({cp, surf, minx, miny, advance, surf->w, surf->h, 0, 0});
  }
  return staged;
}

int ShelfPackGlyphs(std::vector<StagedGlyph>& staged) {
  // Shelf-pack tallest-first. Glyphs at one face/size cluster around a single height, so this is
  // close to optimal and dead simple - no stb_rect_pack needed.
  std::ranges::sort(staged, [](const StagedGlyph& a, const StagedGlyph& b) { return a.h > b.h; });

  int rowX = 0, rowY = 0, rowH = 0, atlasH = 0;
  for (auto& g : staged) {
    if (rowX + g.w + kPad > kAtlasWidth) {
      rowY += rowH + kPad;
      rowX = 0;
      rowH = 0;
    }
    g.atlasX = rowX;
    g.atlasY = rowY;
    rowX += g.w + kPad;
    rowH = std::max(rowH, g.h);
    atlasH = std::max(atlasH, rowY + rowH);
  }
  return atlasH;
}

std::vector<std::uint8_t> CompositeAtlasPixels(const std::vector<StagedGlyph>& staged, const int atlasH) {
  constexpr auto kAtlasWidthU = static_cast<std::size_t>(kAtlasWidth);
  const auto atlasHU = static_cast<std::size_t>(atlasH);
  std::vector<std::uint8_t> pixels(kAtlasWidthU * atlasHU * 4U, 0);
  for (const auto& g : staged) {
    if (g.w <= 0 || g.h <= 0 || g.atlasX < 0 || g.atlasY < 0 || g.atlasX + g.w > kAtlasWidth ||
        g.atlasY + g.h > atlasH) {
      continue;
    }
    // TTF_RenderGlyph_Blended yields an RGBA surface. Just memcpy each row at the destination
    // offset - same pixel format, no conversion needed.
    SDL_Surface* surf = g.surface;
    SDL_LockSurface(surf);
    const auto* src = static_cast<const std::uint8_t*>(surf->pixels);
    const auto glyphW = static_cast<std::size_t>(g.w);
    const auto atlasXU = static_cast<std::size_t>(g.atlasX);
    const auto atlasYU = static_cast<std::size_t>(g.atlasY);
    for (int row = 0; row < g.h; ++row) {
      const std::size_t dstY = atlasYU + static_cast<std::size_t>(row);
      std::uint8_t* dst = pixels.data() + (dstY * kAtlasWidthU + atlasXU) * 4U;
      std::memcpy(dst, src + static_cast<std::ptrdiff_t>(row) * surf->pitch, glyphW * 4U);
    }
    SDL_UnlockSurface(surf);
  }
  return pixels;
}
}  // namespace

std::vector<std::uint32_t> AtlasBaker::DefaultAsciiPrintable() {
  std::vector<std::uint32_t> out;
  out.reserve(95);
  for (std::uint32_t cp = 0x20; cp <= 0x7E; ++cp) out.push_back(cp);
  return out;
}

bool AtlasBaker::Bake(TTF_Font* font, float fontSize, const std::vector<std::uint32_t>& codepoints,
                      const std::string& outPngPath, const std::string& outLuaPath) {
  if (font == nullptr || codepoints.empty()) {
    Logger::Error("AtlasBaker::Bake: null font or empty codepoint set");
    return false;
  }
  const int lineSkip = TTF_GetFontLineSkip(font);

  // Rasterize each codepoint up front. We need width/height to drive the packer; metrics alone
  // wouldn't give the actual rasterized bounds the Blended path produces.
  std::vector<StagedGlyph> staged = StageGlyphs(font, codepoints);
  if (staged.empty()) {
    Logger::Error("AtlasBaker::Bake: no codepoints from the requested set exist in font");
    return false;
  }

  const int atlasH = ShelfPackGlyphs(staged);
  if (atlasH <= 0) {
    DestroyStagedSurfaces(staged);
    Logger::Error("AtlasBaker::Bake: packed atlas height is zero");
    return false;
  }

  const std::vector<std::uint8_t> pixels = CompositeAtlasPixels(staged, atlasH);
  const int writeOk = stbi_write_png(outPngPath.c_str(), kAtlasWidth, atlasH, 4, pixels.data(), kAtlasWidth * 4);
  DestroyStagedSurfaces(staged);
  if (writeOk == 0) {
    Logger::Error("AtlasBaker::Bake: stbi_write_png failed for " + outPngPath);
    return false;
  }

  // Metrics sidecar. Lua return-table so the loader is just dofile + table walk — same shape
  // asset_manifest.lua already uses. Glyphs keyed by codepoint integer; rows packed for easy
  // diffing.
  std::ofstream lua(outLuaPath, std::ios::trunc);
  if (!lua) {
    Logger::Error("AtlasBaker::Bake: cannot open " + outLuaPath);
    return false;
  }
  lua << "-- Generated by AtlasBaker. Do not hand-edit.\n";
  lua << "return {\n";
  lua << "  size = " << fontSize << ",\n";
  lua << "  atlas_width = " << kAtlasWidth << ",\n";
  lua << "  atlas_height = " << atlasH << ",\n";
  lua << "  line_skip = " << lineSkip << ",\n";
  lua << "  glyphs = {\n";
  for (const auto& g : staged) {
    lua << "    [" << g.cp << "] = { x=" << g.atlasX << ", y=" << g.atlasY << ", w=" << g.w << ", h=" << g.h
        << ", advance=" << g.advance << ", minx=" << g.minx << ", miny=" << g.miny << " },\n";
  }
  lua << "  },\n";
  lua << "}\n";
  if (!lua) {
    Logger::Error("AtlasBaker::Bake: write error on " + outLuaPath);
    return false;
  }
  Logger::Info("AtlasBaker: wrote " + std::to_string(staged.size()) + " glyphs to " + outPngPath + " (+ metrics " +
               outLuaPath + ")");
  return true;
}
