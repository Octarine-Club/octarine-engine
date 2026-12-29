#include "AssetManager/AssetManager.h"

#include <SDL3/SDL.h>

#include <filesystem>
#include <set>

#include "AssetManager/AssetPak.h"
#include "Game/GameConfig.h"
#include "General/Logger.h"
#include "General/Utf8Path.h"

namespace {
SDL_ScaleMode ToSdlScaleMode(const ScaleMode mode) {
  switch (mode) {
    case ScaleMode::Linear:
      return SDL_SCALEMODE_LINEAR;
    case ScaleMode::PixelArt:
      return SDL_SCALEMODE_PIXELART;
    case ScaleMode::Nearest:
    default:
      return SDL_SCALEMODE_NEAREST;
  }
}
}  // namespace

AssetManager::~AssetManager() { ClearAssets(); }

// Probes AssetPak by exact and base-relative paths before falling back to loose disk I/O.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
SDL_IOStream* AssetManager::OpenAssetIO(const std::string& fullPath) const {
  if (asset_pak_ != nullptr && asset_pak_->IsOpen()) {
    if (asset_pak_->Contains(fullPath)) {
      if (SDL_IOStream* io = asset_pak_->OpenIO(fullPath); io != nullptr) {
        return io;
      }
    }
    const std::filesystem::path normFullPath = octarine::Utf8Path(fullPath).lexically_normal();
    const std::string normFullStr = octarine::PathToGenericUtf8(normFullPath);
    if (normFullStr != fullPath && asset_pak_->Contains(normFullStr)) {
      if (SDL_IOStream* io = asset_pak_->OpenIO(normFullStr); io != nullptr) {
        return io;
      }
    }
    if (!base_path_.empty()) {
      std::filesystem::path normBase = octarine::Utf8Path(base_path_).lexically_normal();
      while (normBase.filename().empty() && normBase.has_parent_path() && normBase != normBase.root_path()) {
        normBase = normBase.parent_path();
      }
      const std::filesystem::path rel = normFullPath.lexically_relative(normBase);
      if (!rel.empty() && rel != "." && *rel.begin() != "..") {
        const std::string relStr = octarine::PathToGenericUtf8(rel);
        if (asset_pak_->Contains(relStr)) {
          if (SDL_IOStream* io = asset_pak_->OpenIO(relStr); io != nullptr) {
            return io;
          }
        }
      }
    }
#if defined(OCTARINE_SHIPPED) && !defined(OCTARINE_ALLOW_LOOSE_ASSETS)
    // In shipped builds with asset_bundle.pak active, loose filesystem fallback is rejected.
    SDL_SetError("Asset not present in AssetPak (loose file access disabled in shipped build): %s", fullPath.c_str());
    return nullptr;
#endif
  }
  return SDL_IOFromFile(fullPath.c_str(), "rb");
}

void AssetManager::LoadGameConfig(const GameConfig& config) {
  base_path_ = config.GetAssetPath();
  if (const auto defaultMode = config.GetDefaultScaleMode(); defaultMode.has_value()) {
    SetDefaultScaleMode(*defaultMode);
  }
}

void AssetManager::ClearAssets() {
  texture_store_.Clear();
  font_store_.Clear();
  audio_store_.Clear();
  refcounter_.Clear();
}

// Recurses into Acquire(atlasId) when an atlas member is requested (one hop — atlases do not nest).
// NOLINTNEXTLINE(misc-no-recursion)
bool AssetManager::Acquire(const std::string& assetId, SDL_Renderer* renderer, MIX_Mixer* mixer) {
  // Existing reference — just bump the count, no reload.
  if (refcounter_.Has(assetId)) {
    refcounter_.Increment(assetId);
    return true;
  }

  // Already resident with no refcount (legacy load_asset path) — adopt at count 1.
  if (texture_store_.Contains(assetId) || font_store_.Contains(assetId) || audio_store_.Contains(assetId)) {
    refcounter_.Adopt(assetId);
    return true;
  }

  const CatalogEntry* entry = catalog_.Find(assetId);
  if (!entry) {
    Logger::Error("AssetManager::Acquire: id not found in catalog: " + assetId);
    return false;
  }

  // Atlas member: piggy-back on the backing atlas's SDL_Texture* rather than loading the
  // member's source bytes. The atlas gains one refcount per acquired member; releasing the
  // member drops that refcount back. The member id never appears in the texture store, so
  // GetTexture walks the catalog atlas_id -> texture store on lookup.
  if (entry->type == AssetType::Texture && entry->atlasId.has_value()) {
    if (!Acquire(*entry->atlasId, renderer, mixer)) {
      Logger::Error("AssetManager::Acquire: failed to acquire atlas '" + *entry->atlasId + "' for member '" + assetId +
                    "'");
      return false;
    }
    refcounter_.Adopt(assetId);
    return true;
  }

  const bool loaded = LoadFromCatalog(*entry, assetId, renderer, mixer);
  if (loaded) refcounter_.Adopt(assetId);
  return loaded;
}

bool AssetManager::LoadFromCatalog(const CatalogEntry& entry, const std::string& assetId, SDL_Renderer* renderer,
                                   MIX_Mixer* mixer) {
  switch (entry.type) {
    case AssetType::Texture: {
      AddTexture(renderer, assetId, entry.fullPath);
      // Per-asset scale mode from the catalog overrides the project default applied in AddTexture.
      if (entry.scaleMode.has_value()) {
        if (SDL_Texture* texture = texture_store_.Get(assetId)) {
          SDL_SetTextureScaleMode(texture, ToSdlScaleMode(*entry.scaleMode));
        }
      }
      return texture_store_.Contains(assetId);
    }
    case AssetType::Font:
      AddFont(assetId, entry.fullPath, entry.fontSize);
      return font_store_.Contains(assetId);
    case AssetType::Audio:
      if (!mixer) {
        // Audio stack disabled (no mixer was Set — AudioSystem::Init failed at startup and already
        // flipped audioEnabled off). Skip silently so we don't spam per-clip errors on platforms
        // without an audio device (Android emulator, headless CI). Debug-level for dev diagnostics.
        Logger::Info("AssetManager::Acquire: audio disabled, skipping clip: " + assetId);
        return false;
      }
      AddAudioClip(mixer, assetId, entry.fullPath, entry.stream);
      return audio_store_.Contains(assetId);
    case AssetType::UIView:
    case AssetType::UIStyle:
    case AssetType::Tilemap:
    case AssetType::Shader:
      return true;
  }
  return false;
}

// Mutually recursive with UnloadAsset: releasing an atlas member drops its stake in the atlas's
// refcount, which can reach zero and unload it.
// NOLINTNEXTLINE(misc-no-recursion)
void AssetManager::Release(const std::string& assetId) {
  const int remaining = refcounter_.Decrement(assetId);
  if (remaining != 0) return;  // -1 == never acquired / untracked; > 0 == still referenced elsewhere
  UnloadAsset(assetId);
}

void AssetManager::ReleaseAll(const std::vector<std::string>& assetIds) {
  for (const auto& id : assetIds) Release(id);
}

// NOLINTNEXTLINE(misc-no-recursion)
bool AssetManager::Reload(const std::string& assetId, SDL_Renderer* renderer, MIX_Mixer* mixer) {
  const CatalogEntry* entry = catalog_.Find(assetId);
  if (entry == nullptr) {
    Logger::Warn("AssetManager::Reload: id not in catalog: " + assetId);
    return false;
  }
  if (entry->type == AssetType::Texture && entry->atlasId.has_value()) {
    return Reload(*entry->atlasId, renderer, mixer);
  }
  // Only refresh assets that are actually resident - nothing to reload otherwise, and we must
  // not pull in something no scene currently references.
  const bool resident =
      texture_store_.Contains(assetId) || font_store_.Contains(assetId) || audio_store_.Contains(assetId);
  if (!resident) return false;

  // Drop the live handle (refcount untouched), then re-run the catalog load so the new bytes on
  // disk take effect. The texture store bumps its generation on Remove so cached pointers re-resolve.
  UnloadAsset(assetId);
  const bool loaded = LoadFromCatalog(*entry, assetId, renderer, mixer);
  if (!loaded) {
    Logger::Error("AssetManager::Reload: reload failed for " + assetId);
  }
  return loaded;
}

int AssetManager::ReloadByPath(const std::string& absPath, SDL_Renderer* renderer, MIX_Mixer* mixer) {
  std::error_code ec;
  const std::filesystem::path target = std::filesystem::weakly_canonical(octarine::Utf8Path(absPath), ec);
  int reloaded = 0;
  // Collect ids first: Reload mutates the stores, and the texture path can recurse into atlases,
  // so don't reload while iterating the catalog map.
  std::vector<std::string> ids;
  for (const auto& [id, entry] : catalog_.Entries()) {
    const std::filesystem::path entryPath = std::filesystem::weakly_canonical(octarine::Utf8Path(entry.fullPath), ec);
    if (entryPath == target) ids.push_back(id);
  }
  for (const auto& id : ids) {
    if (Reload(id, renderer, mixer)) ++reloaded;
  }
  return reloaded;
}

std::vector<std::string> AssetManager::ResidentSourcePaths() const {
  // Walk the three handle stores, map each resident id back to its catalog source file, and dedupe.
  // One file can back several ids (atlas members share a backing texture), so a set collapses them;
  // ReloadByPath re-expands a path to every id it backs on reload.
  std::set<std::string> paths;
  const auto collect = [&](const auto& store) {
    for (const auto& [id, handle] : store) {
      if (const CatalogEntry* entry = catalog_.Find(id); entry != nullptr && !entry->fullPath.empty()) {
        paths.insert(entry->fullPath);
      }
    }
  };
  collect(texture_store_.All());
  collect(font_store_.All());
  collect(audio_store_.All());
  return {paths.begin(), paths.end()};
}

int AssetManager::RefCount(const std::string& assetId) const { return refcounter_.Count(assetId); }

// Mutually recursive with Release: an atlas member's unload path calls Release(atlasId).
// NOLINTNEXTLINE(misc-no-recursion)
void AssetManager::UnloadAsset(const std::string& assetId) {
  // Atlas-member alias: shares the atlas's SDL_Texture* via catalog redirect, not via a texture
  // store entry. Drop the member's stake in the atlas's refcount and we're done — the SDL handle
  // stays alive until the last member (or the atlas itself) releases.
  if (const CatalogEntry* e = catalog_.Find(assetId); e != nullptr && e->atlasId.has_value()) {
    Release(*e->atlasId);
    Logger::Info("Unloaded atlas member: " + assetId);
    return;
  }
  if (texture_store_.Remove(assetId)) {
    Logger::Info("Unloaded texture: " + assetId);
    return;
  }
  if (font_store_.Remove(assetId)) {
    Logger::Info("Unloaded font: " + assetId);
    return;
  }
  if (audio_store_.Remove(assetId)) {
    Logger::Info("Unloaded audio clip: " + assetId);
  }
}

int AssetManager::AcquireAll(const std::vector<AssetReference>& refs, SDL_Renderer* renderer, MIX_Mixer* mixer) {
  std::set<std::string> seen;
  int acquired = 0;
  for (const auto& ref : refs) {
    if (!seen.insert(ref.id).second) continue;  // dedupe repeated references
    if (Acquire(ref.id, renderer, mixer)) ++acquired;
  }
  return acquired;
}

int AssetManager::Validate(const std::vector<AssetReference>& refs) const {
  // On a baked-manifest build the entry paths are relative to a read-only bundle (APK/.app) with no
  // real filesystem to stat — the bake step already validated existence, so trust the catalog and
  // only check membership. The on-disk check still runs for live (directory-scan) dev builds.
  const bool checkOnDisk = !catalog_.IsFromManifest();
  int failures = 0;
  for (const auto& ref : refs) {
    const CatalogEntry* entry = catalog_.Find(ref.id);
    if (!entry) {
      Logger::Error("Asset validation: id '" + ref.id + "' (referenced by " + ref.context +
                    ") is not in the asset catalog.");
      ++failures;
      continue;
    }
    if (!checkOnDisk) continue;
    std::error_code ec;
    if (!std::filesystem::exists(octarine::Utf8Path(entry->fullPath), ec)) {
      Logger::Error("Asset validation: id '" + ref.id + "' (referenced by " + ref.context +
                    ") maps to a missing file: " + entry->fullPath);
      ++failures;
    }
  }
  return failures;
}

void AssetManager::AddTexture(SDL_Renderer* renderer, const std::string& assetId, const std::string& path) {
  const std::string fullPath = GetFullPath(path);

  // Route through OpenAssetIO so the same path resolves on desktop, an APK asset root, a .app
  // bundle, or — for shipped builds — the OCPK asset bundle.
  SDL_IOStream* io = OpenAssetIO(fullPath);
  if (!io) {
    Logger::Error("Failed to open texture file " + fullPath + ": " + std::string(SDL_GetError()));
    return;
  }
  texture_store_.Add(renderer, assetId, io, fullPath);
}

SDL_Texture* AssetManager::GetTexture(const std::string& assetId) const {
  if (SDL_Texture* texture = texture_store_.Get(assetId)) {
    return texture;
  }
  // Atlas members are never inserted into the texture store directly — resolve the catalog redirect
  // to the backing atlas's SDL_Texture*. One-hop only (atlases do not nest).
  if (const CatalogEntry* e = catalog_.Find(assetId); e != nullptr && e->atlasId.has_value()) {
    return texture_store_.Get(*e->atlasId);
  }
  // No per-frame warning: scene-load validation (AssetManager::Validate) is the authoritative
  // miss check. Renderers tolerate a null texture.
  return nullptr;
}

std::optional<SDL_FRect> AssetManager::GetAtlasSlice(const std::string& assetId) const {
  if (const CatalogEntry* e = catalog_.Find(assetId); e != nullptr) {
    return e->atlasSlice;
  }
  return std::nullopt;
}

void AssetManager::AddFont(const std::string& assetId, const std::string& path, const float fontSize) {
  const std::string fullPath = GetFullPath(path);
  SDL_IOStream* io = OpenAssetIO(fullPath);
  if (!io) {
    Logger::Error("Failed to open font file " + assetId + " from " + fullPath + ": " + std::string(SDL_GetError()));
    return;
  }
  font_store_.Add(assetId, io, fontSize, base_path_,
                  [this](const std::string& relPath) { return OpenAssetIO(GetFullPath(relPath)); });
}

void AssetManager::AddFontFromMemory(const std::string& assetId, const unsigned char* data, const std::size_t len,
                                     const float fontSize) {
  if (data == nullptr || len == 0) {
    Logger::Error("AddFontFromMemory: empty buffer for font " + assetId);
    return;
  }
  // SDL_IOFromConstMem does not copy; the buffer must outlive the stream. TTF_OpenFontIO (inside
  // FontStore::Add) parses the face eagerly, but the intended callers pass compiled-in .rodata that
  // lives for the whole process anyway.
  SDL_IOStream* io = SDL_IOFromConstMem(data, len);
  if (io == nullptr) {
    Logger::Error("AddFontFromMemory: SDL_IOFromConstMem failed for " + assetId + ": " + std::string(SDL_GetError()));
    return;
  }
  // Empty base path: no atlas sidecar probe (the embedded debug font ships no baked atlas).
  font_store_.Add(assetId, io, fontSize, /*basePath=*/"");
}

const GlyphAtlas* AssetManager::GetGlyphAtlas(const std::string& fontAssetId) const {
  return font_store_.GetGlyphAtlas(fontAssetId);
}

void AssetManager::AddAudioClip(MIX_Mixer* mixer, const std::string& assetId, const std::string& path,
                                const bool stream) {
  if (!mixer) {
    Logger::Error("AddAudioClip called with null mixer for: " + assetId);
    return;
  }

  const std::string fullPath = GetFullPath(path);
  SDL_IOStream* io = OpenAssetIO(fullPath);
  if (!io) {
    Logger::Error("Failed to open audio file " + assetId + " from " + fullPath + ": " + std::string(SDL_GetError()));
    return;
  }
  audio_store_.Add(mixer, assetId, io, stream, fullPath);
}

MIX_Audio* AssetManager::GetAudioClip(const std::string& assetId) const { return audio_store_.Get(assetId); }

TTF_Font* AssetManager::GetFont(const std::string& assetId) const { return font_store_.Get(assetId); }

bool AssetManager::AddFallbackFont(const std::string& baseFontId, const std::string& fallbackFontId) {
  return font_store_.AddFallbackFont(baseFontId, fallbackFontId);
}

bool AssetManager::RemoveFallbackFont(const std::string& baseFontId, const std::string& fallbackFontId) {
  return font_store_.RemoveFallbackFont(baseFontId, fallbackFontId);
}

void AssetManager::ClearFallbackFonts(const std::string& baseFontId) { font_store_.ClearFallbackFonts(baseFontId); }

std::vector<std::string> AssetManager::GetFallbackFontIds(const std::string& baseFontId) const {
  return font_store_.GetFallbackFontIds(baseFontId);
}

std::string AssetManager::GetFullPath(const std::string& relativePath) const {
  const std::filesystem::path inputPath = octarine::Utf8Path(relativePath);
  // Absolute paths come from the catalog (already resolved). Only relative paths from
  // user/Lua input need a traversal check to prevent escaping the asset root.
  if (inputPath.is_absolute()) {
    return relativePath;
  }
  std::filesystem::path basePath = octarine::Utf8Path(base_path_).lexically_normal();
  while (basePath.filename().empty() && basePath.has_parent_path() && basePath != basePath.root_path()) {
    basePath = basePath.parent_path();
  }
  const std::filesystem::path assetPath = (basePath / inputPath).lexically_normal();
  const auto rel = assetPath.lexically_relative(basePath);
  if (rel.empty() || *rel.begin() == "..") {
    Logger::Error("AssetManager::GetFullPath: path traversal rejected: " + relativePath);
    return {};
  }
  return octarine::PathToUtf8(assetPath);
}

bool AssetManager::SetTextureScaleMode(const std::string& assetId, const ScaleMode scaleMode) {
  const SDL_ScaleMode sdlMode = ToSdlScaleMode(scaleMode);
  if (texture_store_.SetExplicitScaleMode(assetId, sdlMode)) {
    return true;
  }
  if (const CatalogEntry* e = catalog_.Find(assetId); e != nullptr && e->atlasId.has_value()) {
    return texture_store_.SetExplicitScaleMode(*e->atlasId, sdlMode);
  }
  return false;
}

void AssetManager::SetDefaultScaleMode(const std::string& scaleMode) {
  const auto parsed = ParseScaleModeString(scaleMode);
  if (!parsed.has_value()) {
    Logger::Error("Invalid scale mode: " + scaleMode);
    return;
  }
  const SDL_ScaleMode sdlMode = ToSdlScaleMode(*parsed);
  texture_store_.SetDefaultScaleMode(sdlMode);
  catalog_.UpdateDefaultScaleMode(*parsed);
  for (const auto& [id, texture] : texture_store_.All()) {
    if (texture == nullptr) continue;
    const CatalogEntry* entry = catalog_.Find(id);
    if ((entry == nullptr || !entry->hasExplicitScaleMode) && !texture_store_.HasExplicitScaleMode(id)) {
      SDL_SetTextureScaleMode(texture, sdlMode);
    }
  }
}
