#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "AssetManager/AssetCatalog.h"
#include "AssetManager/AssetPak.h"
#include "AssetManager/AtlasBaker.h"
#include "AssetManager/AudioNormalizer.h"
#include "AssetManager/SdlFileReader.h"
#include "AssetManager/TextureAtlasBaker.h"
#include "Crypto/LuaProtect.h"
#include "Engine/EngineBootstrap.h"
#include "Engine/GameModuleHooks.h"
#include "Game/Game.h"
#include "Game/GameConfig.h"
#include "General/EnvVar.h"
#include "General/Logger.h"
#include "General/Utf8Path.h"
#include "Lua/Bindings/InputSystemLuaBinding.h"
#include "Lua/Bindings/LuaSystemRegistry.h"
#include "Project/ProjectIni.h"
#include "Systems/InputSystem.h"
#include "Systems/ScriptSystem.h"
#include "UI/UIRuntime.h"

namespace {
constexpr const char* kStartupModeBake = "bake";
constexpr const char* kAtlasesDirName = "atlases";
constexpr const char* kPackedAtlasesDirName = "_atlases";
constexpr const char* kAtlasPngSuffix = ".atlas.png";
constexpr const char* kAtlasLuaSuffix = ".atlas.lua";
constexpr const char* kLuaExtension = ".lua";
constexpr const char* kPreviewLuaSuffix = ".preview.lua";
constexpr const char* kParticlesLuaSuffix = ".particles.lua";
constexpr const char* kOctStubSuffix = "octarine_api.lua";

struct ScopedDirCleanup {
  std::vector<std::filesystem::path> dirs;

  ScopedDirCleanup() = default;
  ScopedDirCleanup(const ScopedDirCleanup&) = delete;
  ScopedDirCleanup& operator=(const ScopedDirCleanup&) = delete;
  ScopedDirCleanup(ScopedDirCleanup&&) = delete;
  ScopedDirCleanup& operator=(ScopedDirCleanup&&) = delete;

  ~ScopedDirCleanup() {
    std::error_code ec;
    for (const auto& dir : dirs) {
      std::filesystem::remove_all(dir, ec);
    }
  }
};

std::string TrimWhitespace(std::string_view sv) {
  const auto first = sv.find_first_not_of(" \t\r\n");
  if (first == std::string_view::npos) return {};
  const auto last = sv.find_last_not_of(" \t\r\n");
  return std::string(sv.substr(first, last - first + 1));
}

std::string NormalizeSlashPath(std::string_view raw) {
  std::string out(raw);
  std::replace(out.begin(), out.end(), '\\', '/');
  while (out.starts_with("./")) {
    out.erase(0, 2);
  }
  while (!out.empty() && out.front() == '/') {
    out.erase(0, 1);
  }
  while (!out.empty() && out.back() == '/') {
    out.pop_back();
  }
  return out;
}

std::filesystem::path NormalizeRootPath(const std::filesystem::path& p) {
  std::filesystem::path norm = p.lexically_normal();
  while (norm.filename().empty() && norm.has_parent_path() && norm != norm.root_path()) {
    norm = norm.parent_path();
  }
  return norm;
}

void AppendPatternsFromCsv(std::string_view raw, std::vector<std::string>& out) {
  std::size_t pos = 0;
  while (pos < raw.size()) {
    const std::size_t next = raw.find_first_of(",;", pos);
    const std::size_t len = (next == std::string_view::npos) ? (raw.size() - pos) : (next - pos);
    std::string norm = NormalizeSlashPath(TrimWhitespace(raw.substr(pos, len)));
    if (!norm.empty()) {
      out.push_back(std::move(norm));
    }
    if (next == std::string_view::npos) break;
    pos = next + 1;
  }
}

std::vector<std::string> LoadPackageExcludePatterns(const std::filesystem::path& projectRoot) {
  std::vector<std::string> patterns;
  std::error_code ec;
  const std::filesystem::path projectIniFile = projectRoot / octarine::project::ProjectIni::kFilename;
  if (std::filesystem::is_regular_file(projectIniFile, ec)) {
    size_t iniSize = 0;
    if (void* iniData = SDL_LoadFile(octarine::PathToUtf8(projectIniFile).c_str(), &iniSize)) {
      const std::string iniStr(static_cast<const char*>(iniData), iniSize);
      SDL_free(iniData);
      const auto ini = octarine::project::ProjectIni::Parse(iniStr);
      if (const auto excIt = ini.all.find("package_exclude"); excIt != ini.all.end()) {
        AppendPatternsFromCsv(excIt->second, patterns);
      }
    }
  }
  if (const std::string envExclude = octarine::GetEnvVar("OCTARINE_PACKAGE_EXCLUDE"); !envExclude.empty()) {
    AppendPatternsFromCsv(envExclude, patterns);
  }
  return patterns;
}

bool GlobMatchSegment(std::string_view text, std::string_view pattern) {
  std::size_t ti = 0;
  std::size_t pi = 0;
  std::size_t starPi = std::string_view::npos;
  std::size_t starTi = 0;
  while (ti < text.size()) {
    if (pi < pattern.size() && (pattern[pi] == '?' || pattern[pi] == text[ti])) {
      ++ti;
      ++pi;
    } else if (pi < pattern.size() && pattern[pi] == '*') {
      starPi = pi++;
      starTi = ti;
    } else if (starPi != std::string_view::npos) {
      pi = starPi + 1;
      ti = ++starTi;
    } else {
      return false;
    }
  }
  while (pi < pattern.size() && pattern[pi] == '*') {
    ++pi;
  }
  return pi == pattern.size();
}

std::vector<std::string_view> SplitPathSegments(std::string_view path) {
  std::vector<std::string_view> segs;
  std::size_t pos = 0;
  while (pos < path.size()) {
    const std::size_t slash = path.find('/', pos);
    const std::size_t len = (slash == std::string_view::npos) ? (path.size() - pos) : (slash - pos);
    if (len > 0) {
      segs.push_back(path.substr(pos, len));
    }
    if (slash == std::string_view::npos) break;
    pos = slash + 1;
  }
  return segs;
}

bool GlobMatchSegments(const std::vector<std::string_view>& textSegs, const std::vector<std::string_view>& patSegs) {
  std::size_t ti = 0;
  std::size_t pi = 0;
  std::size_t starPi = std::string_view::npos;
  std::size_t starTi = 0;
  while (ti < textSegs.size()) {
    if (pi < patSegs.size() && patSegs[pi] == "**") {
      starPi = pi++;
      starTi = ti;
    } else if (pi < patSegs.size() && GlobMatchSegment(textSegs[ti], patSegs[pi])) {
      ++ti;
      ++pi;
    } else if (starPi != std::string_view::npos) {
      pi = starPi + 1;
      ti = ++starTi;
    } else {
      return false;
    }
  }
  while (pi < patSegs.size() && patSegs[pi] == "**") {
    ++pi;
  }
  return pi == patSegs.size();
}

bool MatchesExcludePattern(std::string_view normRelPath, std::string_view pattern) {
  if (pattern.empty() || normRelPath.empty()) return false;
  const auto textSegs = SplitPathSegments(normRelPath);
  if (pattern.find('/') == std::string_view::npos) {
    return std::ranges::any_of(textSegs, [pattern](std::string_view seg) { return GlobMatchSegment(seg, pattern); });
  }
  const bool hasWildcard = (pattern.find_first_of("*?") != std::string_view::npos);
  if (!hasWildcard) {
    return normRelPath == pattern || (normRelPath.size() > pattern.size() && normRelPath.starts_with(pattern) &&
                                      normRelPath[pattern.size()] == '/');
  }
  const auto patSegs = SplitPathSegments(pattern);
  return GlobMatchSegments(textSegs, patSegs);
}

bool IsPathExcluded(const std::filesystem::path& filePath, const std::filesystem::path& normalizedRoot,
                    const std::vector<std::string>& patterns) {
  if (patterns.empty()) return false;
  const std::filesystem::path rel = filePath.lexically_normal().lexically_relative(normalizedRoot);
  if (rel.empty() || *rel.begin() == "..") return false;
  const std::string normRel = NormalizeSlashPath(octarine::PathToGenericUtf8(rel));
  return std::ranges::any_of(patterns,
                             [&normRel](const std::string& pat) { return MatchesExcludePattern(normRel, pat); });
}

std::size_t FilterCatalogByExcludePatterns(AssetCatalog& catalog, const std::filesystem::path& normalizedRoot,
                                           const std::vector<std::string>& patterns) {
  if (patterns.empty()) return 0;
  std::vector<CatalogEntry> kept;
  kept.reserve(catalog.Size());
  std::size_t removed = 0;
  for (const auto& [id, entry] : catalog.Entries()) {
    if (IsPathExcluded(octarine::Utf8Path(entry.fullPath), normalizedRoot, patterns)) {
      ++removed;
    } else {
      kept.push_back(entry);
    }
  }
  if (removed > 0) {
    catalog.Clear();
    for (auto& entry : kept) {
      catalog.InsertOrReplace(std::move(entry));
    }
  }
  return removed;
}

bool ShouldSkipBakeRecursiveDir(const std::filesystem::path& dirPath) {
  const std::string name = octarine::PathToUtf8(dirPath.filename());
  if (name.empty() || name.front() == '.') return true;
  return name == "build" || name == "cmake-build-debug" || name == "cmake-build-release" || name == "vcpkg_installed" ||
         name == "atlases" || name == "_atlases" || name == "normalized" || name == "backups" || name == "types" ||
         name == "generated" || name == "node_modules";
}

bool ShouldExcludeLuaScriptFromPak(const std::filesystem::path& path) {
  if (path.extension() != kLuaExtension) return true;
  const std::string filename = octarine::PathToUtf8(path.filename());
  return filename.ends_with(kPreviewLuaSuffix) || filename.ends_with(".atlas.lua") || filename == kOctStubSuffix;
}

void AppendUniqueFile(std::vector<std::string>& out, std::set<std::string>& seen, const std::filesystem::path& p) {
  const std::string norm = octarine::PathToUtf8(p.lexically_normal());
  if (seen.insert(norm).second) {
    out.push_back(norm);
  }
}

void CollectProjectLuaScripts(const std::filesystem::path& root, const std::filesystem::path& normalizedRoot,
                              const std::vector<std::string>& excludePatterns, std::vector<std::string>& out,
                              std::set<std::string>& seen) {
  std::error_code ec;
  for (auto it = std::filesystem::recursive_directory_iterator(
           root, std::filesystem::directory_options::skip_permission_denied, ec);
       it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
    if (ec) {
      ec.clear();
      continue;
    }
    if (it->is_directory(ec) &&
        (ShouldSkipBakeRecursiveDir(it->path()) || IsPathExcluded(it->path(), normalizedRoot, excludePatterns))) {
      it.disable_recursion_pending();
      continue;
    }
    if (!it->is_regular_file(ec) || ShouldExcludeLuaScriptFromPak(it->path())) continue;
    if (IsPathExcluded(it->path(), normalizedRoot, excludePatterns)) continue;
    AppendUniqueFile(out, seen, it->path());
  }
}

void CollectDirectoryFiles(const std::filesystem::path& target, const std::filesystem::path& normalizedRoot,
                           const std::vector<std::string>& excludePatterns, std::vector<std::string>& out,
                           std::set<std::string>& seen) {
  std::error_code ec;
  for (auto it = std::filesystem::recursive_directory_iterator(
           target, std::filesystem::directory_options::skip_permission_denied, ec);
       it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
    if (ec) {
      ec.clear();
      continue;
    }
    if (it->is_directory(ec) &&
        (ShouldSkipBakeRecursiveDir(it->path()) || IsPathExcluded(it->path(), normalizedRoot, excludePatterns))) {
      it.disable_recursion_pending();
      continue;
    }
    if (it->is_regular_file(ec) && !IsPathExcluded(it->path(), normalizedRoot, excludePatterns)) {
      AppendUniqueFile(out, seen, it->path());
    }
  }
}

void CollectPackageIncludeFiles(const std::filesystem::path& root, const std::string& packageIncludeCsv,
                                const std::vector<std::string>& excludePatterns, std::vector<std::string>& out,
                                std::set<std::string>& seen) {
  if (packageIncludeCsv.empty()) return;
  const std::filesystem::path normalizedRoot = NormalizeRootPath(root);
  std::size_t start = 0;
  std::error_code ec;
  while (start < packageIncludeCsv.size()) {
    const std::size_t comma = packageIncludeCsv.find(',', start);
    const std::size_t end = comma == std::string::npos ? packageIncludeCsv.size() : comma;
    const std::string item = TrimWhitespace(std::string_view(packageIncludeCsv).substr(start, end - start));
    start = end + 1;
    if (item.empty()) continue;

    const std::filesystem::path target = (root / octarine::Utf8Path(item)).lexically_normal();
    const std::filesystem::path relCheck = target.lexically_relative(normalizedRoot);
    if (relCheck.empty() || *relCheck.begin() == "..") continue;
    if (IsPathExcluded(target, normalizedRoot, excludePatterns)) continue;

    if (std::filesystem::is_regular_file(target, ec)) {
      AppendUniqueFile(out, seen, target);
    } else if (std::filesystem::is_directory(target, ec)) {
      CollectDirectoryFiles(target, normalizedRoot, excludePatterns, out, seen);
    }
  }
}

inline bool LoadGameForBake(sol::state& lua, const AssetManager& assetManager, const GameConfig& gameConfig) {
  const auto filePath = assetManager.GetFullPath(gameConfig.GetStartupScript());

  Logger::Info("Loading entry script: " + filePath);
  auto bytes = ReadFileViaSDL(filePath, &assetManager);
  if (!bytes) {
    Logger::ErrorLua("Failed to read entry script: " + filePath);
    return false;
  }
  const bool requireProtected = (assetManager.GetAssetPak() != nullptr);
  if (!DecryptLuaBytes(*bytes, requireProtected)) {
    Logger::ErrorLua("Failed to decrypt or verify entry script: " + filePath);
    return false;
  }

  sol::protected_function_result result;
  try {
    result = lua.safe_script(*bytes, sol::script_pass_on_error, "@" + filePath);
  } catch (const std::exception& ex) {
    std::fill(bytes->begin(), bytes->end(), '\0');
    bytes->clear();
    Logger::ErrorLua(ex.what());
    return false;
  }
  std::fill(bytes->begin(), bytes->end(), '\0');
  bytes->clear();

  if (!result.valid()) {
    const sol::error err = result;
    Logger::ErrorLua("Failed to load entry script '" + filePath + "': " + err.what());
    return false;
  }

  Logger::Info("Just opened entry script: " + filePath);
  return true;
}
}  // namespace

bool Game::Bake(const std::string& assetPath, const std::string& scriptsOverrideDir) {
  if (assetPath.empty()) {
    Logger::Error("Bake: no project path provided.");
    return false;
  }

  // Minimal init: GameConfig::LoadConfigFromFile and the engine's file reads (SDL_IOFromFile /
  // SDL_LoadFile) expect the library to be initialized. No video/audio subsystem is needed —
  // the bake validates references and paths only, with no GPU/mixer upload.
  if (!SDL_Init(0)) {
    Logger::Error("Bake: SDL_Init failed: " + std::string(SDL_GetError()));
    return false;
  }

  bool ok = false;
  {
    Game game;  // SDL-free constructor — allocates Registry/EventBus/Renderer, opens no window.
    game.bake_mode_ = true;
    game.startup_mode_ = kStartupModeBake;
    ok = game.RunBakeValidation(assetPath, scriptsOverrideDir);
  }

  SDL_Quit();
  return ok;
}

// End-to-end headless asset baking pipeline (catalog scan, UI validation, atlas packing, audio normalization, pak).
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
bool Game::RunBakeValidation(const std::string& assetPath, const std::string& scriptsOverrideDir) {
  registry_->Set<GameConfig>(GameConfig());
  auto& gameConfig = registry_->Get<GameConfig>();
  if (!gameConfig.LoadConfigFromFile(assetPath)) {
    Logger::Error("Bake: failed to load config from " + assetPath);
    return false;
  }

  // Bake mode: no window/renderer/mixer. Set the engine context first with the bits that do
  // exist; InstallCoreSingletons plumbs ctx.assets once it Sets the AssetManager.
  EngineContext bakeCtx;
  bakeCtx.eventBus = event_bus_.get();
  bakeCtx.config = &gameConfig;
  registry_->Set<EngineContext>(bakeCtx);

  // Shared bootstrap spine. withFramePathCaches=false — bake runs no frames and no audio systems,
  // so the SpriteRenderCache / AudioTrackCache slots are unused.
  engine_bootstrap::InstallCoreSingletons(*registry_, registry_->Get<EngineContext>(), gameConfig.windowWidth,
                                          gameConfig.windowHeight, /*withFramePathCaches=*/false, &lua);
  engine_bootstrap::InstallPoolAndSingletons(*registry_);
  auto& inputSystem = engine_bootstrap::InstallInputSystem(*registry_, event_bus_);
  engine_bootstrap::RegisterAllComponentBindings();
  LuaSystemRegistry::clear();
  LuaSystemRegistry::registerSystem(inputSystem);
  engine_bootstrap::InstallLuaLibraries(lua);
  // Bake doesn't register ScriptSystem as a per-frame system (no frames). A stack instance
  // is enough to install the primitive + component usertypes Lua scripts reference.
  ScriptSystem scriptSystem;
  scriptSystem.CreateLuaBindings(lua);
  engine_bootstrap::InstallLuaModules(lua, *this);
  LuaSystemRegistry::bindAll(lua);
  engine_bootstrap::SetCommonLuaGlobals(lua, gameConfig, startup_mode_, dev_mode_);
  game_module::RegisterDebugUI(*registry_);

  auto& assetManager = registry_->Get<AssetManager>();
  assetManager.LoadGameConfig(gameConfig);

  // Always re-derive the catalog from the real files - never round-trip an existing (possibly
  // stale) manifest sitting in the project dir.
  if (!assetManager.GetCatalog().ScanFilesystem(assetManager.GetBasePath(), lua, gameConfig)) {
    Logger::Error("Bake: catalog scan failed (id collisions). Aborting.");
    return false;
  }

  const std::filesystem::path projectRoot = octarine::Utf8Path(assetPath);
  const std::filesystem::path normalizedProjectRoot = NormalizeRootPath(projectRoot);
  const std::vector<std::string> excludePatterns = LoadPackageExcludePatterns(projectRoot);
  if (const std::size_t excludedCatalog =
          FilterCatalogByExcludePatterns(assetManager.GetCatalog(), normalizedProjectRoot, excludePatterns);
      excludedCatalog > 0) {
    Logger::Info("Bake: excluded " + std::to_string(excludedCatalog) +
                 " catalog asset(s) matching package_exclude patterns");
  }
  if (const std::string raw = octarine::GetEnvVar("OCTARINE_SHADER_TARGETS"); !raw.empty()) {
    std::vector<std::string> allowed;
    std::size_t pos = 0;
    while (pos < raw.size()) {
      const std::size_t next = raw.find_first_of(",;", pos);
      std::string tok = raw.substr(pos, (next == std::string::npos) ? std::string::npos : (next - pos));
      if (!tok.empty()) allowed.push_back(std::move(tok));
      if (next == std::string::npos) break;
      pos = next + 1;
    }
    const std::size_t pruned = assetManager.GetCatalog().FilterShaderTargets(allowed);
    if (pruned > 0) {
      Logger::Info("Bake: filtered out " + std::to_string(pruned) +
                   " shader binary artifact(s) outside OCTARINE_SHADER_TARGETS=" + raw);
    }
  }
  assetManager.GetCatalog().InstallLuaIdTable(lua);
  bake_validation_failures_ += UIRuntime::ValidateCatalogUI(assetManager);

  // Run the startup script. Its scene loads call acquire_scene_assets / load_asset, which in bake
  // mode validate every referenced id against the catalog and tally failures on this Game instead
  // of uploading to a GPU. This is the CI gate: a typo'd or missing asset reference fails the bake.
  if (!LoadGameForBake(lua, assetManager, gameConfig) || (scene_loader_ && scene_loader_->LastLoadFailed())) {
    Logger::Error("Bake: startup or scene script failed during bake validation. Aborting.");
    return false;
  }

  // Clean up temporary bake intermediates (_atlases/ in projectDir and temp normalized audio dir)
  // on scope exit so the project tree stays clean whether bake succeeds or fails.
  ScopedDirCleanup intermediateCleanup;
  const std::filesystem::path packedAtlasesDir = projectRoot / kPackedAtlasesDirName;
  intermediateCleanup.dirs.push_back(packedAtlasesDir);

  // Pack atlases declared by `meta.atlas = <group>` sidecars into <project>/_atlases/<group>.png
  // and mutate member entries to record their slice within each. Runs after scene load so a
  // future `meta.atlas` injection from scene scripts could also be honored. Members tagged
  // `meta.no_atlas = true` skip the pack and ship as loose textures.
  if (!TextureAtlasBaker{}.Run(assetManager.GetCatalog(), assetPath)) {
    Logger::Error("Bake: atlas packing failed. Aborting.");
    return false;
  }

  // Audio ReplayGain pass: for every Audio catalog entry with `meta.normalize=true`,
  // decode via SDL3_mixer MIX_AudioDecoder (non-destructively supporting both .ogg and .wav
  // without lossy re-encoding), measure BS.1770 integrated LUFS, and record the linear
  // ReplayGain multiplier in the catalog so WriteManifest persists it to asset_manifest.lua.
  // Hold a single MIX_Init scope across all normalized audio files so codecs stay warm.
  bool mixInitialized = false;
  for (const auto& [id, entry] : assetManager.GetCatalog().Entries()) {
    if (entry.type != AssetType::Audio || !entry.normalize) continue;
    if (!mixInitialized) {
      mixInitialized = MIX_Init();
    }
    const auto rg = AudioNormalizer::ComputeReplayGain(entry.fullPath);
    if (rg.valid) {
      assetManager.GetCatalog().SetAudioReplayGain(id, rg.linearGain);
      Logger::Info("Bake: ReplayGain for " + id + " = " + std::to_string(rg.linearGain) + " (" +
                   std::to_string(rg.measuredLufs) + " LUFS -> -16.0 LUFS)");
    } else {
      Logger::Warn("Bake: could not measure BS.1770 loudness for " + entry.fullPath + "; keeping replay_gain=1.0");
    }
  }
  if (mixInitialized) {
    MIX_Quit();
  }

  const std::string manifestPath = octarine::PathToUtf8(projectRoot / AssetCatalog::kManifestFilename);
  const bool wrote = assetManager.GetCatalog().WriteManifest(manifestPath, assetPath);
  if (wrote) {
    Logger::Info("Bake: wrote " + std::to_string(assetManager.GetCatalog().Size()) + " entries to " + manifestPath);
  }

  // Glyph atlas pass: for every Font catalog entry, rasterize ASCII printable
  // into a packed PNG + Lua metrics sidecar under `<basePath>/atlases/<asset_id>.atlas.{png,lua}`.
  // Runtime probes for those alongside the .ttf and renders from the atlas when present, falling
  // back to TTF_RenderText_Blended when missing. TTF needs explicit init in bake (Bake() opens
  // SDL_Init(0) only - no video/audio subsystems).
  std::vector<std::string> atlasFiles;
  if (wrote && TTF_Init()) {
    std::error_code assetsEc;
    const std::filesystem::path atlasDir = std::filesystem::exists(projectRoot / "assets", assetsEc)
                                               ? projectRoot / "assets" / kAtlasesDirName
                                               : projectRoot / kAtlasesDirName;
    std::error_code ec;
    std::filesystem::create_directories(atlasDir, ec);
    const auto codepoints = AtlasBaker::DefaultAsciiPrintable();
    for (const auto& [id, entry] : assetManager.GetCatalog().Entries()) {
      if (entry.type != AssetType::Font) continue;
      TTF_Font* font = TTF_OpenFont(entry.fullPath.c_str(), entry.fontSize);
      if (font == nullptr) {
        Logger::Warn("Bake: TTF_OpenFont failed for " + entry.fullPath + " @ " + std::to_string(entry.fontSize) +
                     " - skipping atlas.");
        continue;
      }
      const std::string pngPath = octarine::PathToUtf8(atlasDir / (id + kAtlasPngSuffix));
      const std::string luaPath = octarine::PathToUtf8(atlasDir / (id + kAtlasLuaSuffix));
      if (AtlasBaker::Bake(font, entry.fontSize, codepoints, pngPath, luaPath)) {
        atlasFiles.push_back(pngPath);
        atlasFiles.push_back(luaPath);
      }
      TTF_CloseFont(font);
    }
    TTF_Quit();
  }

  // Pack every cataloged asset (+ any derived atlas files, Lua scripts, w/ optional script
  // overrides) into a single asset_bundle.pak alongside the manifest. Audio loudness
  // normalization is non-destructive via manifest `replay_gain` (computed above before
  // WriteManifest), so source .ogg/.wav bytes are packaged unmodified. Shipped builds
  // (OCTARINE_SHIPPED) open this in place of the loose asset tree; dev builds ignore it.
  // Manifest write is the source-of-truth gate - if that failed, skip the pak so a stale
  // archive doesn't ship.
  if (wrote) {
    std::vector<std::string> extraFiles;
    std::set<std::string> seenExtraFiles;
    for (const auto& f : atlasFiles) {
      AppendUniqueFile(extraFiles, seenExtraFiles, octarine::Utf8Path(f));
    }
    std::map<std::string, std::string> pakOverrides;

    // Always embed the freshly written asset_manifest.lua regardless of package_exclude patterns.
    AppendUniqueFile(extraFiles, seenExtraFiles, projectRoot / AssetCatalog::kManifestFilename);

    // Collect Lua scripts recursively across all project subdirectories (excluding build/preview/generated dirs
    // and any package_exclude patterns).
    CollectProjectLuaScripts(projectRoot, normalizedProjectRoot, excludePatterns, extraFiles, seenExtraFiles);

    // Embed config.ini, project.ini, icon, and any package_include files into the pak so shipped
    // builds with OCTARINE_ALLOW_LOOSE_ASSETS=OFF can load them via AssetPak VFS (ENG-RND-07).
    std::error_code ec;
    const std::filesystem::path configFile = projectRoot / GameConfig::kConfigFileName;
    if (std::filesystem::is_regular_file(configFile, ec)) {
      AppendUniqueFile(extraFiles, seenExtraFiles, configFile);
    }
    const std::filesystem::path projectIniFile = projectRoot / octarine::project::ProjectIni::kFilename;
    if (std::filesystem::is_regular_file(projectIniFile, ec)) {
      AppendUniqueFile(extraFiles, seenExtraFiles, projectIniFile);
      size_t iniSize = 0;
      if (void* iniData = SDL_LoadFile(octarine::PathToUtf8(projectIniFile).c_str(), &iniSize)) {
        const std::string iniStr(static_cast<const char*>(iniData), iniSize);
        SDL_free(iniData);
        const auto ini = octarine::project::ProjectIni::Parse(iniStr);
        if (!ini.icon.empty()) {
          const auto iconPath = (projectRoot / octarine::Utf8Path(ini.icon)).lexically_normal();
          if (std::filesystem::is_regular_file(iconPath, ec)) {
            AppendUniqueFile(extraFiles, seenExtraFiles, iconPath);
          }
        }
        if (const auto incIt = ini.all.find("package_include"); incIt != ini.all.end()) {
          CollectPackageIncludeFiles(projectRoot, incIt->second, excludePatterns, extraFiles, seenExtraFiles);
        }
      }
    }

    // If an external scripts directory is provided (e.g. pre-compiled bytecode staged by CMake),
    // map the project-relative script paths to their compiled override locations.
    // Skip *.particles.lua so sandboxed particle presets remain plain text inside the encrypted pak.
    if (!scriptsOverrideDir.empty()) {
      const std::filesystem::path overrideRoot = octarine::Utf8Path(scriptsOverrideDir);
      for (const auto& file : extraFiles) {
        const std::filesystem::path filePath = octarine::Utf8Path(file);
        const std::string filename = octarine::PathToUtf8(filePath.filename());
        if (!AssetPak::ShouldCompileLuaScript(filename)) {
          continue;
        }
        const std::filesystem::path rel = std::filesystem::relative(filePath, projectRoot, ec);
        if (!ec && !rel.empty()) {
          const std::filesystem::path staged = overrideRoot / rel;
          if (std::filesystem::exists(staged, ec)) {
            pakOverrides[octarine::PathToGenericUtf8(rel)] = octarine::PathToUtf8(staged);
          }
        }
      }
    }

    // Write a sorted index of baked *.particles.lua relative paths so particles.load_dir()
    // can enumerate presets inside encrypted AssetPak builds where loose files are disabled.
    std::vector<std::string> particlePresetRelPaths;
    for (const auto& file : extraFiles) {
      const std::filesystem::path filePath = octarine::Utf8Path(file);
      if (octarine::PathToUtf8(filePath.filename()).ends_with(kParticlesLuaSuffix)) {
        const std::filesystem::path rel = std::filesystem::relative(filePath, projectRoot, ec);
        if (!ec && !rel.empty()) {
          particlePresetRelPaths.push_back(octarine::PathToGenericUtf8(rel));
        }
      }
    }
    std::filesystem::path particleIndexFile;
    if (!particlePresetRelPaths.empty()) {
      std::sort(particlePresetRelPaths.begin(), particlePresetRelPaths.end());
      particleIndexFile = projectRoot / "particle_presets.index";
      std::ofstream idxOut(particleIndexFile, std::ios::binary | std::ios::trunc);
      if (idxOut.is_open()) {
        for (const std::string& rel : particlePresetRelPaths) {
          idxOut << rel << '\n';
        }
        idxOut.close();
        AppendUniqueFile(extraFiles, seenExtraFiles, particleIndexFile);
      } else {
        particleIndexFile.clear();
      }
    }

    const std::string pakPath = octarine::PathToUtf8(projectRoot / AssetPak::kDefaultFilename);
    const bool packedOk = AssetPak::Pack(assetManager.GetCatalog(), pakPath, assetPath, extraFiles, pakOverrides);
    if (!particleIndexFile.empty()) {
      std::filesystem::remove(particleIndexFile, ec);
    }
    if (!packedOk) {
      Logger::Error("Bake: AssetPak::Pack failed for " + pakPath);
      return false;
    }
  }

  if (bake_validation_failures_ > 0) {
    Logger::Error("Bake: " + std::to_string(bake_validation_failures_) +
                  " unresolved asset reference(s) across scenes. Build is broken.");
    return false;
  }
  return wrote;
}
