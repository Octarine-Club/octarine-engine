#include "AssetManager/AssetCatalog.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <sol/sol.hpp>
#include <string>

#include "AssetManager/AssetPak.h"
#include "Crypto/LuaProtect.h"
#include "Game/GameConfig.h"
#include "General/Logger.h"
#include "General/LuaEscape.h"

namespace {
namespace fs = std::filesystem;

// Classify a file by extension. `.meta` sidecars and anything unrecognized return nullopt.
std::optional<AssetType> ClassifyByExtension(const fs::path& path) {
  std::string filename = path.filename().string();
  std::transform(filename.begin(), filename.end(), filename.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (filename.ends_with(".shader.json")) return AssetType::Shader;

  std::string ext = path.extension().string();
  std::transform(ext.begin(), ext.end(), ext.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

  if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".bmp") return AssetType::Texture;
  if (ext == ".ttf" || ext == ".otf") return AssetType::Font;
  if (ext == ".wav" || ext == ".ogg" || ext == ".mp3" || ext == ".flac") return AssetType::Audio;
  if (ext == ".oxml") return AssetType::UIView;
  if (ext == ".oss") return AssetType::UIStyle;
  if (ext == ".ldtk" || ext == ".ldtkl") return AssetType::Tilemap;
  if (ext == ".spv" || ext == ".msl" || ext == ".dxil" || ext == ".metallib" || ext == ".wgsl") {
    if (filename.find(".override.") != std::string::npos) return std::nullopt;
    return AssetType::Shader;
  }
  return std::nullopt;
}

std::optional<ScaleMode> ParseScaleMode(const std::string& s) {
  if (const auto parsed = ParseScaleModeString(s)) return *parsed;
  Logger::Warn("AssetCatalog: unknown scale_mode '" + s + "', ignoring");
  return std::nullopt;
}

// Inverse of toAssetTypeString - parse the manifest's `type` field back to an AssetType.
std::optional<AssetType> ParseAssetType(const std::string& s) {
  if (s == "texture") return AssetType::Texture;
  if (s == "font") return AssetType::Font;
  if (s == "audio_clip") return AssetType::Audio;
  if (s == "ui_view") return AssetType::UIView;
  if (s == "ui_style") return AssetType::UIStyle;
  if (s == "tilemap") return AssetType::Tilemap;
  if (s == "shader") return AssetType::Shader;
  return std::nullopt;
}

// Resolve a manifest's relative `file` to the same stored form the directory scan produces: an
// absolute, normalized native path. A re-rooted absolute path means the loaders' GetFullPath
// (base / path) is a no-op on it, exactly as it is for scanned entries. The one exception is an
// empty root (Android: SDL_IOFromFile resolves against the APK asset root) — there the relative
// path is kept verbatim so SDL does the resolution.
std::string ReRootAssetPath(const fs::path& root, const std::string& file) {
  if (root.empty()) return fs::path(file).lexically_normal().generic_string();
  std::error_code ec;
  return fs::absolute(root / file, ec).lexically_normal().string();
}

// Format a glyph size for use in a font id suffix: whole sizes render without a decimal point
// ("16" not "16.0"), fractional sizes keep enough precision to stay unique ("10.5").
// Guards against non-finite and out-of-range floats to prevent float-to-integer UB and invalid Lua.
std::string FormatFontSize(float size) {
  if (!std::isfinite(size)) {
    return "0";
  }
  constexpr double kSafeIntBound = 9007199254740992.0;  // 2^53, well inside long long range
  const auto d = static_cast<double>(size);
  if (d == std::floor(d) && d >= -kSafeIntBound && d <= kSafeIntBound) {
    return std::to_string(static_cast<long long>(d));
  }
  std::string s = std::to_string(size);
  // Trim trailing zeros from the default 6-digit float formatting.
  if (s.find('.') != std::string::npos) {
    s.erase(s.find_last_not_of('0') + 1, std::string::npos);
    if (!s.empty() && s.back() == '.') s.pop_back();
  }
  return s;
}

TextureMeta ParseTextureMeta(const sol::table& t) {
  TextureMeta meta;
  if (const sol::optional<std::string> id = t["id"]; id) meta.id = *id;
  if (const sol::optional<std::string> mode = t["scale_mode"]; mode) meta.scaleMode = ParseScaleMode(*mode);
  if (const sol::optional<std::string> atlas = t["atlas"]; atlas) meta.atlas = *atlas;
  if (const sol::optional<bool> noAtlas = t["no_atlas"]; noAtlas) meta.noAtlas = *noAtlas;
  return meta;
}

std::optional<FontSizeEntry> ParseFontSizeEntry(const sol::object& v) {
  if (v.is<float>()) {
    return FontSizeEntry{std::nullopt, v.as<float>()};
  }
  if (!v.is<sol::table>()) {
    return std::nullopt;
  }
  const sol::table entryTab = v.as<sol::table>();
  FontSizeEntry entry;
  if (const sol::optional<std::string> eid = entryTab["id"]; eid) entry.id = *eid;
  if (const sol::optional<float> esize = entryTab["size"]; esize) entry.size = *esize;
  return entry;
}

FontMeta ParseFontMeta(const sol::table& t) {
  FontMeta meta;
  if (const sol::optional<std::string> id = t["id"]; id) meta.id = *id;
  if (const sol::optional<sol::table> sizes = t["sizes"]; sizes) {
    for (const auto& [_, v] : *sizes) {
      if (auto entry = ParseFontSizeEntry(v)) {
        meta.sizes.push_back(std::move(*entry));
      }
    }
  } else if (const sol::optional<float> single = t["size"]; single) {
    meta.sizes.emplace_back(std::nullopt, *single);
  }
  return meta;
}

AudioMeta ParseAudioMeta(const sol::table& t) {
  AudioMeta meta;
  if (const sol::optional<std::string> id = t["id"]; id) meta.id = *id;
  if (const sol::optional<bool> stream = t["stream"]; stream) meta.stream = *stream;
  if (const sol::optional<bool> normalize = t["normalize"]; normalize) meta.normalize = *normalize;
  return meta;
}

std::optional<std::string> ParseSidecarId(const std::optional<sol::table>& sidecar) {
  if (!sidecar) return std::nullopt;
  if (const sol::optional<std::string> id = (*sidecar)["id"]; id) return *id;
  return std::nullopt;
}

// Load `<file>.meta` next to an asset, if present, into a Lua table. Returns nullopt when there
// is no sidecar or it fails to produce a table (errors are logged and treated as "use defaults").
std::optional<sol::table> LoadSidecar(sol::state& lua, const fs::path& assetPath) {
  const fs::path metaPath = fs::path(assetPath).concat(".meta");
  std::error_code ec;
  if (!fs::exists(metaPath, ec)) return std::nullopt;

  sol::protected_function_result result = lua.safe_script_file(metaPath.string(), sol::script_pass_on_error);
  if (!result.valid()) {
    const sol::error err = result;
    Logger::Error("AssetCatalog: failed to parse sidecar '" + metaPath.string() + "': " + err.what());
    return std::nullopt;
  }
  if (result.return_count() == 0 || !result[0].is<sol::table>()) {
    Logger::Warn("AssetCatalog: sidecar did not return a table, ignoring: " + metaPath.string());
    return std::nullopt;
  }
  return result[0].get<sol::table>();
}
}  // namespace

namespace {
// Pull the project default scale mode out of GameConfig (shared by the Build/ScanFilesystem
// GameConfig overloads).
std::optional<ScaleMode> DefaultScaleModeFromConfig(const GameConfig& gameConfig) {
  if (const auto cfgMode = gameConfig.GetDefaultScaleMode(); cfgMode.has_value()) {
    return ParseScaleMode(*cfgMode);
  }
  return std::nullopt;
}

void ApplyManifestTextureFields(CatalogEntry& entry, const sol::table& e) {
  if (const sol::optional<std::string> mode = e["scale_mode"]; mode) entry.scaleMode = ParseScaleMode(*mode);
  entry.hasExplicitScaleMode = e["explicit_scale_mode"].get_or(false);
  if (const sol::optional<std::string> atlas = e["atlas"]; atlas) entry.atlas = *atlas;
  if (const sol::optional<bool> noAtlas = e["no_atlas"]; noAtlas) entry.noAtlas = *noAtlas;
  if (const sol::optional<std::string> atlasId = e["atlas_id"]; atlasId) entry.atlasId = *atlasId;
  if (const sol::optional<sol::table> slice = e["atlas_slice"]; slice) {
    SDL_FRect r{};
    r.x = (*slice)["x"].get_or(0.0F);
    r.y = (*slice)["y"].get_or(0.0F);
    r.w = (*slice)["w"].get_or(0.0F);
    r.h = (*slice)["h"].get_or(0.0F);
    entry.atlasSlice = r;
  }
}

std::optional<CatalogEntry> ParseManifestEntry(const std::string& id, const sol::object& value, const fs::path& root) {
  if (!value.is<sol::table>()) {
    Logger::Error("AssetCatalog: manifest entry '" + id + "' is not a table; skipping.");
    return std::nullopt;
  }
  const sol::table e = value;
  const sol::optional<std::string> typeStr = e["type"];
  const sol::optional<std::string> file = e["file"];
  if (!typeStr || !file) {
    Logger::Error("AssetCatalog: manifest entry '" + id + "' missing required 'type'/'file'; skipping.");
    return std::nullopt;
  }
  const std::optional<AssetType> type = ParseAssetType(*typeStr);
  if (!type) {
    Logger::Error("AssetCatalog: manifest entry '" + id + "' has unknown type '" + *typeStr + "'; skipping.");
    return std::nullopt;
  }

  CatalogEntry entry;
  entry.type = *type;
  entry.id = id;
  entry.fullPath = ReRootAssetPath(root, *file);
  switch (*type) {
    case AssetType::Texture:
      ApplyManifestTextureFields(entry, e);
      break;
    case AssetType::Font:
      entry.fontSize = e["font_size"].get_or(0.0F);
      break;
    case AssetType::Audio: {
      entry.stream = e["stream"].get_or(false);
      entry.normalize = e["normalize"].get_or(false);
      const float rg = e["replay_gain"].get_or(1.0F);
      entry.replayGain = (std::isfinite(rg) && rg > 0.0F) ? rg : 1.0F;
      break;
    }
    case AssetType::UIView:
    case AssetType::UIStyle:
    case AssetType::Tilemap:
    case AssetType::Shader:
      break;
  }
  return entry;
}
}  // namespace

bool AssetCatalog::Build(const std::string& basePath, sol::state& lua, const GameConfig& gameConfig, bool allowManifest,
                         const AssetPak* pak) {
  return Build(basePath, lua, DefaultScaleModeFromConfig(gameConfig), allowManifest, pak,
               gameConfig.GetAssetScanDirs());
}

bool AssetCatalog::Build(const std::string& basePath, sol::state& lua, std::optional<ScaleMode> defaultScaleMode,
                         bool allowManifest, const AssetPak* pak, const std::vector<std::string>& scanDirs) {
  // Shipped builds (allowManifest) carry a baked manifest at the root (or embedded in asset_bundle.pak).
  // Check the pak first so shipped games can run with zero loose files on disk.
  if (allowManifest) {
    if (pak != nullptr && pak->IsOpen() && pak->Contains(kManifestFilename)) {
      if (SDL_IOStream* io = pak->OpenIO(kManifestFilename)) {
        Logger::Warn("AssetCatalog: loading baked manifest directly from AssetPak");
        return LoadManifestFromStream(io, lua, basePath,
                                      std::string("@") + AssetPak::kDefaultFilename + ":" + kManifestFilename);
      }
    }
#if defined(OCTARINE_SHIPPED) && !defined(OCTARINE_ALLOW_LOOSE_ASSETS)
    Logger::Error("AssetCatalog: rejected loose manifest or filesystem scan in shipped build");
    return false;
#endif

    const fs::path manifestPath = fs::path(basePath) / kManifestFilename;
    const std::string manifestStr = manifestPath.string();
    if (SDL_IOStream* probe = SDL_IOFromFile(manifestStr.c_str(), "rb"); probe != nullptr) {
      SDL_CloseIO(probe);
      Logger::Warn("AssetCatalog: baked manifest found, loading (scan skipped): " + manifestStr);
      return LoadManifest(manifestStr, lua, basePath);
    }
    Logger::Warn(std::string("AssetCatalog: manifest load allowed but no ") + kManifestFilename +
                 " at root; scanning.");
  }
  return ScanFilesystem(basePath, lua, defaultScaleMode, scanDirs);
}

bool AssetCatalog::ScanFilesystem(const std::string& basePath, sol::state& lua, const GameConfig& gameConfig) {
  return ScanFilesystem(basePath, lua, DefaultScaleModeFromConfig(gameConfig), gameConfig.GetAssetScanDirs());
}

namespace {
bool IsGeneratedBakeDirectory(const fs::path& dirPath) {
  const std::string name = dirPath.filename().string();
  return name == "atlases" || name == "_atlases" || name == "normalized";
}

bool ShouldSkipCatalogDirectory(const fs::path& dirPath, const int depth, const bool scanningProjectRoot) {
  if (IsGeneratedBakeDirectory(dirPath)) {
    return true;
  }
  const std::string name = dirPath.filename().string();
  if (name.empty() || name[0] == '.' || name == "node_modules" || name == "backups") {
    return true;
  }
  if (!scanningProjectRoot || depth > 0) {
    return false;
  }
  static constexpr std::string_view kRootOnlySkippedDirs[] = {
      "build", "cloud", "dist", "docs", "generated", "lua_types", "native", "reports", "saves", "tools", "types",
  };
  return std::find(std::begin(kRootOnlySkippedDirs), std::end(kRootOnlySkippedDirs), name) !=
         std::end(kRootOnlySkippedDirs);
}

bool IsGeneratedAtlasArtifact(const fs::path& path) {
  const std::string filename = path.filename().string();
  return filename.ends_with(".atlas.png") || filename.ends_with(".atlas.lua");
}

template <typename InsertFn>
void ScanCatalogFile(const fs::path& path, sol::state& lua, const std::optional<ScaleMode> defaultScaleMode,
                     InsertFn&& insert) {
  if (path.extension() == ".meta" || IsGeneratedAtlasArtifact(path)) return;
  const std::optional<AssetType> type = ClassifyByExtension(path);
  if (!type) return;

  std::error_code ec;
  const std::string fullPath = fs::absolute(path, ec).lexically_normal().string();
  const std::string stem = path.stem().string();
  const std::optional<sol::table> sidecar = LoadSidecar(lua, path);

  switch (*type) {
    case AssetType::Texture: {
      TextureMeta meta = sidecar ? ParseTextureMeta(*sidecar) : TextureMeta{};
      const bool explicitScale = meta.scaleMode.has_value();
      meta.applyDefaults(defaultScaleMode);
      CatalogEntry entry;
      entry.type = AssetType::Texture;
      entry.id = meta.id.value_or(stem);
      entry.fullPath = fullPath;
      entry.scaleMode = meta.scaleMode;
      entry.hasExplicitScaleMode = explicitScale;
      entry.atlas = meta.atlas;
      entry.noAtlas = meta.noAtlas;
      insert(std::move(entry));
      break;
    }
    case AssetType::Font: {
      FontMeta meta = sidecar ? ParseFontMeta(*sidecar) : FontMeta{};
      meta.applyDefaults();
      const std::string base = meta.id.value_or(stem);
      for (const auto& entryInfo : meta.sizes) {
        CatalogEntry entry;
        entry.type = AssetType::Font;
        entry.id = entryInfo.id.value_or(base + "-" + FormatFontSize(entryInfo.size));
        entry.fullPath = fullPath;
        entry.fontSize = entryInfo.size;
        insert(std::move(entry));
      }
      break;
    }
    case AssetType::Audio: {
      AudioMeta meta = sidecar ? ParseAudioMeta(*sidecar) : AudioMeta{};
      meta.applyDefaults();
      CatalogEntry entry;
      entry.type = AssetType::Audio;
      entry.id = meta.id.value_or(stem);
      entry.fullPath = fullPath;
      entry.stream = meta.stream;
      entry.normalize = meta.normalize;
      insert(std::move(entry));
      break;
    }
    case AssetType::UIView:
    case AssetType::UIStyle:
    case AssetType::Tilemap:
    case AssetType::Shader: {
      CatalogEntry entry;
      entry.type = *type;
      entry.id = ParseSidecarId(sidecar).value_or(path.filename().string());
      entry.fullPath = fullPath;
      insert(std::move(entry));
      break;
    }
  }
}

int SafeFloatToInt(const float v) noexcept {
  if (!std::isfinite(v)) {
    return 0;
  }
  const double clamped = std::clamp(static_cast<double>(v), static_cast<double>(std::numeric_limits<int>::min()),
                                    static_cast<double>(std::numeric_limits<int>::max()));
  return static_cast<int>(clamped);
}

void WriteTextureManifestFields(std::ostream& out, const CatalogEntry& entry) {
  if (entry.scaleMode.has_value()) {
    out << ", scale_mode = \"" << toScaleModeString(*entry.scaleMode) << "\"";
  }
  if (entry.hasExplicitScaleMode) {
    out << ", explicit_scale_mode = true";
  }
  if (entry.atlas.has_value()) {
    out << ", atlas = \"" << EscapeLua(*entry.atlas) << "\"";
  }
  if (entry.noAtlas) {
    out << ", no_atlas = true";
  }
  if (entry.atlasId.has_value()) {
    out << ", atlas_id = \"" << EscapeLua(*entry.atlasId) << "\"";
  }
  if (entry.atlasSlice.has_value()) {
    const auto& s = *entry.atlasSlice;
    out << ", atlas_slice = { x = " << SafeFloatToInt(s.x) << ", y = " << SafeFloatToInt(s.y)
        << ", w = " << SafeFloatToInt(s.w) << ", h = " << SafeFloatToInt(s.h) << " }";
  }
}

bool IsPathWithinRoot(const fs::path& candidate, const fs::path& canonicalRoot) {
  auto rootIt = canonicalRoot.begin();
  auto candIt = candidate.begin();
  for (; rootIt != canonicalRoot.end(); ++rootIt, ++candIt) {
    if (candIt == candidate.end() || *candIt != *rootIt) {
      return false;
    }
  }
  return true;
}

std::optional<fs::path> ResolveContainedScanDir(const fs::path& root, const fs::path& canonicalRoot,
                                                const std::string& relDir) {
  const fs::path rel = fs::path(relDir).lexically_normal();
  if (rel.is_absolute() || rel.has_root_path() || rel.empty() || *rel.begin() == "..") {
    Logger::Warn("AssetCatalog: ignoring invalid scan dir '" + relDir + "' (must be relative to project root).");
    return std::nullopt;
  }
  std::error_code ec;
  const fs::path sub = root / rel;
  if (!fs::exists(sub, ec) || !fs::is_directory(sub, ec)) {
    Logger::Warn("AssetCatalog: configured AssetScanDirs entry does not exist: " + sub.string());
    return std::nullopt;
  }
  fs::path canonicalSub = fs::weakly_canonical(sub, ec);
  if (ec || !IsPathWithinRoot(canonicalSub, canonicalRoot)) {
    Logger::Warn("AssetCatalog: ignoring scan dir outside project root: " + relDir);
    return std::nullopt;
  }
  return canonicalSub;
}

template <typename InsertFn>
void WalkCatalogTree(const fs::path& scanRoot, sol::state& lua, const std::optional<ScaleMode> defaultScaleMode,
                     const bool scanningProjectRoot, InsertFn&& insert) {
  std::error_code ec;
  for (auto it = fs::recursive_directory_iterator(scanRoot, fs::directory_options::skip_permission_denied, ec);
       it != fs::recursive_directory_iterator(); it.increment(ec)) {
    if (ec) {
      Logger::Warn("AssetCatalog: directory iteration error: " + ec.message());
      ec.clear();
      continue;
    }
    if (it->is_directory(ec) && ShouldSkipCatalogDirectory(it->path(), it.depth(), scanningProjectRoot)) {
      it.disable_recursion_pending();
      continue;
    }
    if (!it->is_regular_file(ec)) continue;
    ScanCatalogFile(it->path(), lua, defaultScaleMode, insert);
  }
}
}  // namespace

bool AssetCatalog::ScanFilesystem(const std::string& basePath, sol::state& lua,
                                  std::optional<ScaleMode> defaultScaleMode, const std::vector<std::string>& scanDirs) {
  entries_.clear();
  from_manifest_ = false;
  last_base_path_ = basePath;
  last_default_scale_mode_ = defaultScaleMode;
  last_scan_dirs_ = scanDirs;

  std::error_code ec;
  const fs::path root(basePath);
  if (!fs::exists(root, ec)) {
    Logger::Error("AssetCatalog: base path does not exist: " + basePath);
    return false;
  }
  Logger::Info("AssetCatalog: scanning filesystem at " + basePath);

  bool ok = true;
  // Insert one entry, reporting (and rejecting) id collisions with both contributing paths.
  const auto insert = [&](CatalogEntry entry) {
    if (const auto it = entries_.find(entry.id); it != entries_.end()) {
      Logger::Error("AssetCatalog: id collision '" + entry.id + "' between '" + it->second.fullPath + "' and '" +
                    entry.fullPath + "'. Use a meta.id override to disambiguate.");
      ok = false;
      return;
    }
    entries_.emplace(entry.id, std::move(entry));
  };

  if (scanDirs.empty()) {
    WalkCatalogTree(root, lua, defaultScaleMode, true, insert);
  } else {
    const fs::path canonicalRoot = fs::weakly_canonical(root, ec);
    std::vector<fs::path> visitedDirs;
    for (const auto& relDir : scanDirs) {
      const auto resolved = ResolveContainedScanDir(root, canonicalRoot, relDir);
      if (!resolved) continue;
      if (std::find(visitedDirs.begin(), visitedDirs.end(), *resolved) != visitedDirs.end()) continue;
      visitedDirs.push_back(*resolved);
      WalkCatalogTree(*resolved, lua, defaultScaleMode, false, insert);
    }
  }

  Logger::Info("AssetCatalog: built " + std::to_string(entries_.size()) + " entries from " + basePath +
               (ok ? "" : " (with id collisions)"));
  return ok;
}

bool AssetCatalog::Rescan(sol::state& lua) {
  if (from_manifest_ || last_base_path_.empty()) {
    return false;
  }
  const std::string basePath = last_base_path_;
  const std::optional<ScaleMode> defaultScaleMode = last_default_scale_mode_;
  const std::vector<std::string> scanDirs = last_scan_dirs_;
  return ScanFilesystem(basePath, lua, defaultScaleMode, scanDirs);
}

bool AssetCatalog::LoadManifest(const std::string& manifestPath, sol::state& lua, const std::string& basePath) {
  // Read manifest bytes through SDL_IO so the same path works inside an APK / .app bundle (where
  // Lua's stock fopen-based loader cannot reach AAssetManager / bundle Resources).
  SDL_IOStream* io = SDL_IOFromFile(manifestPath.c_str(), "rb");
  if (!io) {
    Logger::Error("AssetCatalog: failed to open manifest '" + manifestPath + "': " + SDL_GetError());
    return false;
  }
  return LoadManifestFromStream(io, lua, basePath, "@" + manifestPath);
}

bool AssetCatalog::LoadManifestFromStream(SDL_IOStream* io, sol::state& lua, const std::string& basePath,
                                          const std::string& debugChunkName) {
  entries_.clear();
  from_manifest_ = false;
  last_base_path_.clear();
  last_default_scale_mode_.reset();
  last_scan_dirs_.clear();

  if (io == nullptr) {
    Logger::Error("AssetCatalog: null manifest stream provided (" + debugChunkName + ")");
    return false;
  }

  std::size_t size = 0;
  void* data = SDL_LoadFile_IO(io, &size, true);  // closes io
  if (!data) {
    Logger::Error("AssetCatalog: failed to read manifest (" + debugChunkName + "): " + SDL_GetError());
    return false;
  }
  std::string chunk(static_cast<const char*>(data), size);
  SDL_free(data);
  if (!DecryptLuaBytes(chunk)) {
    Logger::Error("AssetCatalog: failed to decrypt or verify manifest (" + debugChunkName + ")");
    return false;
  }

  sol::protected_function_result result = lua.safe_script(chunk, sol::script_pass_on_error, debugChunkName);
  std::fill(chunk.begin(), chunk.end(), '\0');
  chunk.clear();
  if (!result.valid()) {
    const sol::error err = result;
    Logger::Error("AssetCatalog: failed to load manifest (" + debugChunkName + "): " + err.what());
    return false;
  }
  if (result.return_count() == 0 || !result[0].is<sol::table>()) {
    Logger::Error("AssetCatalog: manifest did not return a table: " + debugChunkName);
    return false;
  }

  const fs::path root(basePath);
  const sol::table table = result[0];
  bool ok = true;

  for (const auto& [key, value] : table) {
    if (!key.is<std::string>()) {
      Logger::Error("AssetCatalog: manifest entry has non-string key in " + debugChunkName);
      ok = false;
      continue;
    }
    std::string id = key.as<std::string>();
    auto entry = ParseManifestEntry(id, value, root);
    if (!entry) {
      ok = false;
      continue;
    }
    entries_.emplace(std::move(id), std::move(*entry));
  }

  from_manifest_ = true;
  // Logged at Warn level so it remains visible in shipped builds (which default to
  // warn-level logging) as confirmation that the baked catalog is in use.
  Logger::Warn("AssetCatalog: loaded " + std::to_string(entries_.size()) + " entries from manifest (" + debugChunkName +
               ")" + (ok ? "" : " (with malformed entries skipped)"));
  return ok;
}

const CatalogEntry* AssetCatalog::Find(const std::string& id) const {
  const auto it = entries_.find(id);
  return it == entries_.end() ? nullptr : &it->second;
}

void AssetCatalog::InsertOrReplace(CatalogEntry entry) {
  const std::string id = entry.id;
  entries_.insert_or_assign(id, std::move(entry));
}

void AssetCatalog::SetAtlasMembership(const std::string& memberId, std::string atlasId, SDL_FRect atlasSlice) {
  const auto it = entries_.find(memberId);
  if (it == entries_.end()) return;
  it->second.atlasId = std::move(atlasId);
  it->second.atlasSlice = atlasSlice;
}

void AssetCatalog::SetAudioReplayGain(const std::string& assetId, const float replayGain) {
  const auto it = entries_.find(assetId);
  if (it == entries_.end() || it->second.type != AssetType::Audio) return;
  if (std::isfinite(replayGain) && replayGain > 0.0F) {
    it->second.replayGain = replayGain;
  }
}

void AssetCatalog::UpdateDefaultScaleMode(const ScaleMode newDefault) {
  for (auto& [id, entry] : entries_) {
    if (entry.type == AssetType::Texture && !entry.hasExplicitScaleMode) {
      entry.scaleMode = newDefault;
    }
  }
}

namespace {
std::string LowerAsciiString(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

std::string NormalizeShaderExt(std::string s) {
  s = LowerAsciiString(std::move(s));
  if (!s.empty() && s[0] == '.') s.erase(0, 1);
  return s;
}

bool ShouldKeepShaderArtifact(const CatalogEntry& entry, const std::vector<std::string>& lowerAllowed) {
  if (entry.type != AssetType::Shader) return true;
  const fs::path p(entry.fullPath);
  if (LowerAsciiString(p.filename().string()).ends_with(".shader.json")) return true;
  const std::string ext = NormalizeShaderExt(p.extension().string());
  return std::find(lowerAllowed.begin(), lowerAllowed.end(), ext) != lowerAllowed.end();
}
}  // namespace

std::size_t AssetCatalog::FilterShaderTargets(const std::vector<std::string>& allowedFormats) {
  if (allowedFormats.empty()) return 0;
  std::vector<std::string> lowerAllowed;
  lowerAllowed.reserve(allowedFormats.size());
  for (const auto& f : allowedFormats) {
    if (std::string ext = NormalizeShaderExt(f); !ext.empty()) {
      lowerAllowed.push_back(std::move(ext));
    }
  }
  if (lowerAllowed.empty()) return 0;

  std::size_t removed = 0;
  for (auto it = entries_.begin(); it != entries_.end();) {
    if (ShouldKeepShaderArtifact(it->second, lowerAllowed)) {
      ++it;
    } else {
      it = entries_.erase(it);
      ++removed;
    }
  }
  return removed;
}

void AssetCatalog::DumpToLog() const {
  for (const auto& [id, entry] : entries_) {
    Logger::Info(std::string("  catalog[") + toAssetTypeString(entry.type) + "] " + id + " -> " + entry.fullPath);
  }
}

std::string ResolveManifestRelativePath(const std::string& fullPath, const std::filesystem::path& root) {
  const std::filesystem::path normFull = std::filesystem::path(fullPath).lexically_normal();
  std::filesystem::path rel = normFull.lexically_relative(root);
  std::error_code ec;
  if (rel.empty() || *rel.begin() == "..") {
    rel = std::filesystem::relative(normFull, root, ec);
  }
  return (ec || rel.empty() || *rel.begin() == "..") ? fullPath : rel.generic_string();
}

bool AssetCatalog::WriteManifest(const std::string& outPath, const std::string& basePath) const {
  std::ofstream out(outPath, std::ios::binary);
  if (!out.is_open()) {
    Logger::Error("AssetCatalog: failed to open manifest for writing: " + outPath);
    return false;
  }

  const fs::path root = fs::path(basePath).lexically_normal();

  out << "-- Auto-generated by `OctarineEngine <project> -m bake`. Do not edit by hand.\n";
  out << "-- Maps asset id -> { type, file (relative to the asset root), metadata }.\n";
  out << "return {\n";

  // entries_ is a std::map, so iteration is id-sorted and the manifest is deterministic.
  for (const auto& [id, entry] : entries_) {
    const std::string file = ResolveManifestRelativePath(entry.fullPath, root);

    out << "  [\"" << EscapeLua(id) << "\"] = { type = \"" << toAssetTypeString(entry.type) << "\", file = \""
        << EscapeLua(file) << "\"";

    switch (entry.type) {
      case AssetType::Texture:
        WriteTextureManifestFields(out, entry);
        break;
      case AssetType::Font:
        out << ", font_size = " << FormatFontSize(entry.fontSize);
        break;
      case AssetType::Audio:
        out << ", stream = " << (entry.stream ? "true" : "false");
        out << ", normalize = " << (entry.normalize ? "true" : "false");
        if (std::isfinite(entry.replayGain) && std::abs(entry.replayGain - 1.0F) > 1e-6F) {
          out << ", replay_gain = " << entry.replayGain;
        }
        break;
      case AssetType::UIView:
      case AssetType::UIStyle:
      case AssetType::Tilemap:
      case AssetType::Shader:
        break;
    }

    out << " },\n";
  }

  out << "}\n";
  return out.good();
}

void AssetCatalog::InstallLuaIdTable(sol::state& lua, const std::string& globalName) const {
  sol::table ids = lua.create_table();
  for (const auto& [id, _] : entries_) {
    ids.raw_set(id, id);
  }

  // Raise on any key not backed by a real asset id — turns a typo into an immediate scripting
  // error rather than a silent bad-string load downstream.
  sol::table meta = lua.create_table();
  meta.set_function("__index", [](sol::this_state ts, const sol::table&, const std::string& key) -> sol::object {
    luaL_error(ts, "Unknown asset id: '%s'", key.c_str());
    return sol::lua_nil;
  });
  ids[sol::metatable_key] = meta;

  lua[globalName] = ids;
}
