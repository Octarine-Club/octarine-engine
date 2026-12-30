#include "AssetManager/FontStore.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <memory>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

#include "AssetManager/GlyphAtlas.h"
#include "General/Logger.h"

namespace {
bool OpenGlyphAtlasPair(const std::string& relPng, const std::string& relLua, const std::string& basePath,
                        const FontStore::IoOpener& openIO, SDL_IOStream*& pngStream, SDL_IOStream*& luaStream) {
  if (openIO) {
    pngStream = openIO(relPng);
    if (pngStream == nullptr) return false;
    luaStream = openIO(relLua);
  } else if (!basePath.empty()) {
    const std::filesystem::path atlasPng = std::filesystem::path(basePath) / relPng;
    const std::filesystem::path atlasLua = std::filesystem::path(basePath) / relLua;
    pngStream = SDL_IOFromFile(atlasPng.string().c_str(), "rb");
    if (pngStream == nullptr) return false;
    luaStream = SDL_IOFromFile(atlasLua.string().c_str(), "rb");
  } else {
    return false;
  }

  if (luaStream != nullptr) return true;
  SDL_CloseIO(pngStream);
  pngStream = nullptr;
  return false;
}

std::unique_ptr<GlyphAtlas> TryLoadGlyphAtlas(const std::string& id, const std::string& basePath,
                                              const FontStore::IoOpener& openIO) {
  // Probe for a glyph-atlas sidecar pair. The bake step writes them under
  // assets/atlases/ (or legacy atlases/) <asset_id>.atlas.{png,lua}; presence is the opt-in.
  // When openIO is provided (e.g. via AssetManager), streams resolve through asset_bundle.pak
  // or loose files alike.
  constexpr std::string_view kCandidatePrefixes[] = {"assets/atlases/", "atlases/"};

  for (const std::string_view prefix : kCandidatePrefixes) {
    const std::string relPng = std::string(prefix) + id + ".atlas.png";
    const std::string relLua = std::string(prefix) + id + ".atlas.lua";
    SDL_IOStream* pngStream = nullptr;
    SDL_IOStream* luaStream = nullptr;
    if (OpenGlyphAtlasPair(relPng, relLua, basePath, openIO, pngStream, luaStream)) {
      auto atlas = std::make_unique<GlyphAtlas>();
      if (atlas->Load(pngStream, luaStream, relPng, relLua)) {
        return atlas;
      }
      return nullptr;
    }
  }
  return nullptr;
}
}  // namespace

// Out-of-line so the unique_ptr<GlyphAtlas> members can be destroyed/moved where GlyphAtlas is a
// complete type (the header only forward-declares it).
FontStore::FontStore() = default;
FontStore::FontStore(FontStore&&) noexcept = default;
FontStore& FontStore::operator=(FontStore&&) noexcept = default;
FontStore::~FontStore() { Clear(); }

TTF_Font* FontStore::Add(const std::string& id, SDL_IOStream* io, const float fontSize, const std::string& basePath,
                         const IoOpener& openIO) {
  const Sint64 ioSize = (io != nullptr) ? SDL_GetIOSize(io) : -1;
  TTF_Font* font = TTF_OpenFontIO(io, true, fontSize);  // closes the stream
  if (!font) {
    Logger::Error("Failed to load font " + id + ": " + std::string(SDL_GetError()));
    return nullptr;
  }

  if (const auto it = fonts_.find(id); it != fonts_.end()) {
    Logger::Warn("Replacing existing font: " + id);
    EraseScaledCopies(id);
    TTF_ClearFallbackFonts(it->second);
    DetachFontFromAllFallbacks(it->second);
    TTF_CloseFont(it->second);
    it->second = font;
  } else {
    fonts_.emplace(id, font);
  }
  font_source_bytes_[id] = ioSize > 0 ? static_cast<std::size_t>(ioSize) : 0U;
  base_sizes_[id] = fontSize;
  glyph_atlases_.erase(id);
  ReattachBaseFallbacks(id);
  ReattachReferrersForFallback(id);
  ++generation_;

  Logger::Info("Added font: " + id);

  if (auto atlas = TryLoadGlyphAtlas(id, basePath, openIO)) {
    glyph_atlases_[id] = std::move(atlas);
  }

  return font;
}

TTF_Font* FontStore::Get(const std::string& id) const {
  const auto it = fonts_.find(id);
  return it == fonts_.end() ? nullptr : it->second;
}

TTF_Font* FontStore::GetScaled(const std::string& id, const float scale) const {
  TTF_Font* baseFont = Get(id);
  if (baseFont == nullptr || !std::isfinite(scale) || scale <= 0.05F) {
    return baseFont;
  }
  constexpr int kMinScaleKey = 10;
  constexpr int kMaxScaleKey = 800;
  constexpr int kUnitScaleMin = 99;
  constexpr int kUnitScaleMax = 101;

  const int scaleKey = std::clamp(static_cast<int>(std::lround(scale * 100.0F)), kMinScaleKey, kMaxScaleKey);
  if (scaleKey >= kUnitScaleMin && scaleKey <= kUnitScaleMax) {
    return baseFont;
  }
  bool createdNew = false;
  TTF_Font* copy = GetOrCreateScaledCopy(id, scaleKey, createdNew);
  if (createdNew && copy != nullptr) {
    AttachScaledFallbacks(id, scaleKey);
  }
  return copy;
}

bool FontStore::AddFallbackFont(const std::string& baseFontId, const std::string& fallbackFontId) {
  if (baseFontId == fallbackFontId) {
    Logger::Warn("FontStore::AddFallbackFont: cannot add font '" + baseFontId + "' as fallback to itself");
    return false;
  }
  TTF_Font* baseFont = Get(baseFontId);
  TTF_Font* fallbackFont = Get(fallbackFontId);
  if (baseFont == nullptr || fallbackFont == nullptr) {
    Logger::Warn("FontStore::AddFallbackFont: base '" + baseFontId + "' or fallback '" + fallbackFontId +
                 "' is not loaded");
    return false;
  }
  auto& list = fallback_ids_[baseFontId];
  if (std::ranges::find(list, fallbackFontId) != list.end()) {
    return true;
  }
  if (WouldCreateFallbackCycle(baseFontId, fallbackFontId)) {
    Logger::Warn("FontStore::AddFallbackFont: cycle rejected between '" + baseFontId + "' and '" + fallbackFontId +
                 "'");
    return false;
  }
  if (!TTF_AddFallbackFont(baseFont, fallbackFont)) {
    Logger::Error("FontStore::AddFallbackFont: TTF_AddFallbackFont failed for '" + baseFontId + "' -> '" +
                  fallbackFontId + "': " + std::string(SDL_GetError()));
    return false;
  }
  list.push_back(fallbackFontId);

  std::vector<int> existingScaleKeys;
  for (const auto& [key, entry] : scaled_fonts_) {
    if (key.first == baseFontId && entry.font != nullptr) {
      existingScaleKeys.push_back(key.second);
    }
  }
  for (const int scaleKey : existingScaleKeys) {
    const float normalizedScale = static_cast<float>(scaleKey) / 100.0F;
    TTF_Font* scaledFb = GetScaled(fallbackFontId, normalizedScale);
    const auto baseIt = scaled_fonts_.find(std::make_pair(baseFontId, scaleKey));
    if (scaledFb != nullptr && baseIt != scaled_fonts_.end() && baseIt->second.font != nullptr &&
        scaledFb != baseIt->second.font) {
      TTF_AddFallbackFont(baseIt->second.font, scaledFb);
    }
  }
  ++generation_;
  return true;
}

bool FontStore::RemoveFallbackFont(const std::string& baseFontId, const std::string& fallbackFontId) {
  const auto fbIt = fallback_ids_.find(baseFontId);
  if (fbIt == fallback_ids_.end()) return false;
  auto& list = fbIt->second;
  const auto pos = std::ranges::find(list, fallbackFontId);
  if (pos == list.end()) return false;
  list.erase(pos);
  if (list.empty()) {
    fallback_ids_.erase(fbIt);
  }

  TTF_Font* baseFont = Get(baseFontId);
  TTF_Font* fallbackFont = Get(fallbackFontId);
  if (baseFont != nullptr && fallbackFont != nullptr) {
    TTF_RemoveFallbackFont(baseFont, fallbackFont);
  }
  for (const auto& [key, entry] : scaled_fonts_) {
    if (key.first != baseFontId || entry.font == nullptr) continue;
    TTF_Font* scaledFb = fallbackFont;
    if (const auto scaledIt = scaled_fonts_.find(std::make_pair(fallbackFontId, key.second));
        scaledIt != scaled_fonts_.end()) {
      scaledFb = scaledIt->second.font;
    }
    if (scaledFb != nullptr) {
      TTF_RemoveFallbackFont(entry.font, scaledFb);
    }
  }
  ++generation_;
  return true;
}

void FontStore::ClearFallbackFonts(const std::string& baseFontId) {
  const bool hadEntries = fallback_ids_.erase(baseFontId) > 0;
  if (TTF_Font* baseFont = Get(baseFontId); baseFont != nullptr) {
    TTF_ClearFallbackFonts(baseFont);
  }
  for (const auto& [key, entry] : scaled_fonts_) {
    if (key.first == baseFontId && entry.font != nullptr) {
      TTF_ClearFallbackFonts(entry.font);
    }
  }
  if (hadEntries) {
    ++generation_;
  }
}

std::vector<std::string> FontStore::GetFallbackFontIds(const std::string& baseFontId) const {
  const auto it = fallback_ids_.find(baseFontId);
  return it == fallback_ids_.end() ? std::vector<std::string>{} : it->second;
}

float FontStore::GetBaseSize(const std::string& id) const {
  const auto it = base_sizes_.find(id);
  return it == base_sizes_.end() ? 0.0F : it->second;
}

const GlyphAtlas* FontStore::GetGlyphAtlas(const std::string& id) const {
  const auto it = glyph_atlases_.find(id);
  return it == glyph_atlases_.end() ? nullptr : it->second.get();
}

bool FontStore::Remove(const std::string& id) {
  const auto it = fonts_.find(id);
  if (it == fonts_.end()) return false;
  EraseScaledCopies(id);
  TTF_ClearFallbackFonts(it->second);
  DetachFontFromAllFallbacks(it->second);
  TTF_CloseFont(it->second);
  fonts_.erase(it);
  font_source_bytes_.erase(id);
  base_sizes_.erase(id);
  glyph_atlases_.erase(id);
  fallback_ids_.erase(id);
  for (auto fbIt = fallback_ids_.begin(); fbIt != fallback_ids_.end();) {
    auto& list = fbIt->second;
    std::erase(list, id);
    fbIt = list.empty() ? fallback_ids_.erase(fbIt) : std::next(fbIt);
  }
  ++generation_;
  return true;
}

void FontStore::Clear() {
  // Teardown invariant: detach every fallback chain across all base and scaled fonts BEFORE
  // closing any TTF_Font* so SDL3_ttf never dereferences a freed fallback font.
  for (const auto& [key, entry] : scaled_fonts_) {
    if (entry.font != nullptr) {
      TTF_ClearFallbackFonts(entry.font);
    }
  }
  for (const auto& [id, font] : fonts_) {
    if (font != nullptr) {
      TTF_ClearFallbackFonts(font);
    }
  }
  for (const auto& [key, entry] : scaled_fonts_) {
    TTF_CloseFont(entry.font);
  }
  scaled_fonts_.clear();
  scaled_lru_.clear();
  for (const auto& [id, font] : fonts_) {
    TTF_CloseFont(font);
  }
  fonts_.clear();
  font_source_bytes_.clear();
  base_sizes_.clear();
  fallback_ids_.clear();
  glyph_atlases_.clear();
  ++generation_;
}

std::size_t FontStore::GetGlyphAtlasMemoryBytes() const noexcept {
  std::size_t totalBytes = 0U;
  for (const auto& [id, atlas] : glyph_atlases_) {
    if (atlas != nullptr) {
      totalBytes += atlas->GetEstimatedMemoryBytes();
    }
  }
  return totalBytes;
}

std::size_t FontStore::GetEstimatedMemoryBytes() const noexcept {
  // Include loaded TTF source buffer bytes, resident GlyphAtlas CPU pixel buffers and glyph maps,
  // plus lightweight bookkeeping per scaled font handle.
  constexpr std::size_t kEstimatedScaledHandleBytes = 4096U;
  std::size_t totalBytes = GetGlyphAtlasMemoryBytes();
  for (const auto& [id, bytes] : font_source_bytes_) {
    totalBytes += bytes;
  }
  totalBytes += scaled_fonts_.size() * kEstimatedScaledHandleBytes;
  return totalBytes;
}

bool FontStore::WouldCreateFallbackCycle(const std::string& baseFontId, const std::string& fallbackFontId) const {
  std::set<std::string> visited;
  std::vector<std::string> stack{fallbackFontId};
  while (!stack.empty()) {
    std::string cur = std::move(stack.back());
    stack.pop_back();
    if (cur == baseFontId) return true;
    if (!visited.insert(cur).second) continue;
    if (const auto it = fallback_ids_.find(cur); it != fallback_ids_.end()) {
      for (const std::string& next : it->second) {
        stack.push_back(next);
      }
    }
  }
  return false;
}

TTF_Font* FontStore::GetOrCreateScaledCopy(const std::string& id, const int scaleKey, bool& createdNew) const {
  createdNew = false;
  TTF_Font* baseFont = Get(id);
  if (baseFont == nullptr) {
    return nullptr;
  }
  constexpr std::size_t kMaxScaledCacheEntries = 256;
  const auto key = std::make_pair(id, scaleKey);
  if (const auto it = scaled_fonts_.find(key); it != scaled_fonts_.end()) {
    scaled_lru_.splice(scaled_lru_.begin(), scaled_lru_, it->second.lruIt);
    return it->second.font;
  }
  float baseSize = GetBaseSize(id);
  if (baseSize <= 0.0F) {
    baseSize = TTF_GetFontSize(baseFont);
  }
  if (baseSize <= 0.0F) {
    return baseFont;
  }
  if (scaled_fonts_.size() >= kMaxScaledCacheEntries) {
    EvictOldestScaledFont();
  }
  TTF_Font* copy = TTF_CopyFont(baseFont);
  if (copy == nullptr) {
    return baseFont;
  }
  TTF_ClearFallbackFonts(copy);
  const float normalizedScale = static_cast<float>(scaleKey) / 100.0F;
  TTF_SetFontSize(copy, baseSize * normalizedScale);
  scaled_lru_.push_front(key);
  scaled_fonts_.emplace(key, ScaledFontEntry{copy, scaled_lru_.begin()});
  createdNew = true;
  return copy;
}

void FontStore::AttachScaledFallbacksForNode(const std::string& curId, const int scaleKey,
                                             std::vector<std::string>& worklist, std::set<std::string>& visited) const {
  const auto fbIt = fallback_ids_.find(curId);
  const auto curKey = std::make_pair(curId, scaleKey);
  if (fbIt == fallback_ids_.end() || !scaled_fonts_.contains(curKey)) return;

  for (const std::string& fbId : fbIt->second) {
    bool createdFb = false;
    TTF_Font* scaledFb = GetOrCreateScaledCopy(fbId, scaleKey, createdFb);
    const auto curIt = scaled_fonts_.find(curKey);
    if (curIt == scaled_fonts_.end() || curIt->second.font == nullptr) {
      return;
    }
    if (scaledFb != nullptr && scaledFb != curIt->second.font) {
      TTF_AddFallbackFont(curIt->second.font, scaledFb);
    }
    if (createdFb && scaledFb != nullptr && visited.insert(fbId).second) {
      worklist.push_back(fbId);
    }
  }
}

void FontStore::AttachScaledFallbacks(const std::string& baseFontId, const int scaleKey) const {
  std::vector<std::string> worklist{baseFontId};
  std::set<std::string> visited{baseFontId};

  for (std::size_t idx = 0; idx < worklist.size(); ++idx) {
    const std::string curId = worklist[idx];
    AttachScaledFallbacksForNode(curId, scaleKey, worklist, visited);
  }
}

void FontStore::DetachFontFromAllFallbacks(TTF_Font* target) const {
  if (target == nullptr) return;
  for (const auto& [id, font] : fonts_) {
    if (font != nullptr && font != target) {
      TTF_RemoveFallbackFont(font, target);
    }
  }
  for (const auto& [key, entry] : scaled_fonts_) {
    if (entry.font != nullptr && entry.font != target) {
      TTF_RemoveFallbackFont(entry.font, target);
    }
  }
}

void FontStore::ReattachBaseFallbacks(const std::string& baseFontId) {
  TTF_Font* baseFont = Get(baseFontId);
  const auto fbIt = fallback_ids_.find(baseFontId);
  if (baseFont == nullptr || fbIt == fallback_ids_.end()) return;
  for (const std::string& fbId : fbIt->second) {
    if (TTF_Font* fbFont = Get(fbId); fbFont != nullptr && fbFont != baseFont) {
      TTF_AddFallbackFont(baseFont, fbFont);
    }
  }
}

void FontStore::ReattachReferrersForFallback(const std::string& fallbackFontId) {
  std::vector<std::string> referrers;
  for (const auto& [baseId, list] : fallback_ids_) {
    if (std::ranges::find(list, fallbackFontId) != list.end()) {
      referrers.push_back(baseId);
    }
  }
  for (const std::string& baseId : referrers) {
    EraseScaledCopies(baseId);
    if (TTF_Font* baseFont = Get(baseId); baseFont != nullptr) {
      TTF_ClearFallbackFonts(baseFont);
      ReattachBaseFallbacks(baseId);
    }
  }
}

void FontStore::EraseScaledCopies(const std::string& id) {
  for (auto it = scaled_fonts_.begin(); it != scaled_fonts_.end();) {
    if (it->first.first == id) {
      TTF_ClearFallbackFonts(it->second.font);
      DetachFontFromAllFallbacks(it->second.font);
      scaled_lru_.erase(it->second.lruIt);
      TTF_CloseFont(it->second.font);
      it = scaled_fonts_.erase(it);
    } else {
      ++it;
    }
  }
}

void FontStore::EvictOldestScaledFont() const {
  if (scaled_lru_.empty()) return;
  const ScaledKey evictKey = scaled_lru_.back();
  scaled_lru_.pop_back();
  if (const auto it = scaled_fonts_.find(evictKey); it != scaled_fonts_.end()) {
    TTF_ClearFallbackFonts(it->second.font);
    DetachFontFromAllFallbacks(it->second.font);
    TTF_CloseFont(it->second.font);
    scaled_fonts_.erase(it);
  }
}
