// Unit tests for Game::Bake package_exclude filtering (project.ini + OCTARINE_PACKAGE_EXCLUDE)
// and cleanup of temporary bake intermediates (_atlases/ and normalized/).

#include <SDL3/SDL.h>
#include <SDL3_image/SDL_image.h>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "AssetManager/AssetCatalog.h"
#include "AssetManager/AssetPak.h"
#include "Game/Game.h"
#include "General/EnvVar.h"
#include "General/Logger.h"
#include "General/Utf8Path.h"
#include "TestHarness.h"

using octarine::test::Check;

namespace {

struct ScopedEnvVar {
  std::string name;
  std::string prevValue;
  bool hadPrev{false};

  ScopedEnvVar(std::string envName, const std::string& newValue)
      : name(std::move(envName)), prevValue(octarine::GetEnvVar(name.c_str())), hadPrev(!prevValue.empty()) {
    Set(newValue);
  }

  ScopedEnvVar(const ScopedEnvVar&) = delete;
  ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
  ScopedEnvVar(ScopedEnvVar&&) = delete;
  ScopedEnvVar& operator=(ScopedEnvVar&&) = delete;

  ~ScopedEnvVar() {
    if (hadPrev) {
      Set(prevValue);
    } else {
      Unset();
    }
  }

  void Set(const std::string& val) const {
#ifdef _WIN32
    _putenv_s(name.c_str(), val.c_str());
#else
    setenv(name.c_str(), val.c_str(), 1);
#endif
  }

  void Unset() const {
#ifdef _WIN32
    _putenv_s(name.c_str(), "");
#else
    unsetenv(name.c_str());
#endif
  }
};

void WriteText(const std::filesystem::path& path, const std::string& content) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

bool WriteSolidPng(const std::filesystem::path& path, int w, int h, Uint8 r, Uint8 g, Uint8 b) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  SDL_Surface* surf = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
  if (surf == nullptr) return false;
  const Uint32 pixel = SDL_MapSurfaceRGBA(surf, r, g, b, 255);
  SDL_FillSurfaceRect(surf, nullptr, pixel);
  const bool ok = IMG_SavePNG(surf, octarine::PathToUtf8(path).c_str());
  SDL_DestroySurface(surf);
  return ok;
}

void WriteMinimalPcmWav(const std::filesystem::path& path) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  constexpr std::uint32_t kSampleRate = 48000;
  constexpr std::uint16_t kChannels = 1;
  constexpr std::uint16_t kBitsPerSample = 16;
  constexpr std::uint32_t kNumSamples = 4800;  // 0.1s
  constexpr std::uint32_t kDataBytes = kNumSamples * kChannels * (kBitsPerSample / 8);
  constexpr std::uint32_t kRiffSize = 36 + kDataBytes;
  constexpr std::uint32_t kFmtSize = 16;
  constexpr std::uint16_t kAudioFormat = 1;
  constexpr std::uint32_t kByteRate = kSampleRate * kChannels * (kBitsPerSample / 8);
  constexpr std::uint16_t kBlockAlign = kChannels * (kBitsPerSample / 8);

  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write("RIFF", 4);
  out.write(reinterpret_cast<const char*>(&kRiffSize), 4);
  out.write("WAVE", 4);
  out.write("fmt ", 4);
  out.write(reinterpret_cast<const char*>(&kFmtSize), 4);
  out.write(reinterpret_cast<const char*>(&kAudioFormat), 2);
  out.write(reinterpret_cast<const char*>(&kChannels), 2);
  out.write(reinterpret_cast<const char*>(&kSampleRate), 4);
  out.write(reinterpret_cast<const char*>(&kByteRate), 4);
  out.write(reinterpret_cast<const char*>(&kBlockAlign), 2);
  out.write(reinterpret_cast<const char*>(&kBitsPerSample), 2);
  out.write("data", 4);
  out.write(reinterpret_cast<const char*>(&kDataBytes), 4);

  std::vector<std::int16_t> samples(kNumSamples, 0);
  for (std::uint32_t i = 0; i < kNumSamples; ++i) {
    samples[i] = ((i / 24) % 2 == 0) ? static_cast<std::int16_t>(6000) : static_cast<std::int16_t>(-6000);
  }
  out.write(reinterpret_cast<const char*>(samples.data()), static_cast<std::streamsize>(kDataBytes));
}

std::string ReadFileText(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {(std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()};
}

void BuildExcludeFixture(const std::filesystem::path& projDir) {
  WriteText(projDir / "config.ini",
            "Title=ExcludeBakeTest\nStartupScript=main.lua\nBaseResolutionWidth=320\nBaseResolutionHeight=240\n");
  WriteText(projDir / "main.lua", "return {}\n");
  WriteText(projDir / "project.ini",
            "name=ExcludeBakeTest\n"
            "package_id=com.test.excludebake\n"
            "version_name=1.0.0\n"
            "package_include=data\n"
            "package_exclude=dev_tools, assets/raw; *.tmp.lua, scripts/verify_*.lua\n");

  // Kept files
  WriteSolidPng(projDir / "assets" / "images" / "hero.png", 8, 8, 50, 150, 250);
  WriteText(projDir / "assets" / "images" / "hero.png.meta", "return { atlas = 'ui' }\n");
  WriteMinimalPcmWav(projDir / "assets" / "sounds" / "click.wav");
  WriteText(projDir / "assets" / "sounds" / "click.wav.meta", "return { normalize = true }\n");
  WriteText(projDir / "scripts" / "game.lua", "return { ok = true }\n");
  WriteText(projDir / "data" / "keep.json", "{\"keep\":true}\n");

  // Excluded files (via project.ini package_exclude and built-in skipped dirs)
  WriteSolidPng(projDir / "assets" / "raw" / "concept.png", 8, 8, 255, 0, 0);
  WriteText(projDir / "dev_tools" / "cheat.lua", "return 'excluded'\n");
  WriteText(projDir / "scripts" / "scratch.tmp.lua", "return 'excluded'\n");
  WriteText(projDir / "scripts" / "verify_hud.lua", "return 'excluded'\n");
  WriteText(projDir / "data" / "dev_tools" / "secret.json", "{\"secret\":true}\n");
  WriteText(projDir / "data" / "backups" / "old_save.json", "{\"backup\":true}\n");

  // Excluded via env var in second pass
  WriteText(projDir / "scripts" / "env_only_skip.lua", "return 'env_excluded'\n");
  WriteSolidPng(projDir / "assets" / "images" / "env_skip.png", 4, 4, 0, 255, 0);
}

}  // namespace

OCTARINE_TEST_SUITE(GameBakeExcludeTest) {
  Logger::Init();

  const std::filesystem::path projDir = std::filesystem::temp_directory_path() / "octarine_game_bake_exclude_test";
  std::error_code ec;
  std::filesystem::remove_all(projDir, ec);
  BuildExcludeFixture(projDir);

  std::cout << "[bake-exclude: project.ini + OCTARINE_PACKAGE_EXCLUDE filtering and intermediate cleanup]\n";
  {
    ScopedEnvVar envExclude("OCTARINE_PACKAGE_EXCLUDE", "scripts/env_only_skip.lua; assets/images/env_skip.png");

    const bool ok = Game::Bake(octarine::PathToUtf8(projDir));
    Check(ok, "Game::Bake succeeds with package_exclude, atlas packing, and audio normalization");

    // Verify bake intermediates are cleaned up from projectDir after bake completes.
    Check(!std::filesystem::exists(projDir / "_atlases", ec),
          "_atlases/ intermediate directory is cleaned up from project tree after bake");
    Check(!std::filesystem::exists(projDir / "normalized", ec),
          "normalized/ intermediate directory is not left dirty in project tree after bake");

    // Verify asset_manifest.lua excludes filtered assets and keeps non-excluded assets.
    const std::string manifest = ReadFileText(projDir / AssetCatalog::kManifestFilename);
    Check(manifest.find("hero.png") != std::string::npos, "asset_manifest.lua contains kept hero.png");
    Check(manifest.find("_atlases/ui.png") != std::string::npos,
          "asset_manifest.lua references packed _atlases/ui.png");
    Check(manifest.find("concept.png") == std::string::npos,
          "asset_manifest.lua excludes assets/raw/concept.png via project.ini package_exclude");
    Check(manifest.find("env_skip.png") == std::string::npos,
          "asset_manifest.lua excludes env_skip.png via OCTARINE_PACKAGE_EXCLUDE");

    // Verify asset_bundle.pak contains kept assets + packed atlas + normalized audio, and excludes filtered items.
    AssetPak pak;
    Check(pak.Open(octarine::PathToUtf8(projDir / AssetPak::kDefaultFilename)), "AssetPak::Open succeeds on baked pak");
    Check(pak.Contains("main.lua"), "pak contains main.lua");
    Check(pak.Contains("scripts/game.lua"), "pak contains non-excluded scripts/game.lua");
    Check(pak.Contains("data/keep.json"), "pak contains non-excluded package_include data/keep.json");
    Check(pak.Contains("_atlases/ui.png"), "pak bundles _atlases/ui.png before intermediate cleanup");
    Check(pak.Contains("assets/sounds/click.wav"), "pak bundles normalized assets/sounds/click.wav");
    Check(pak.Contains("asset_manifest.lua"), "pak embeds asset_manifest.lua");

    Check(!pak.Contains("assets/raw/concept.png"), "pak excludes assets/raw/concept.png");
    Check(!pak.Contains("dev_tools/cheat.lua"), "pak excludes dev_tools/cheat.lua");
    Check(!pak.Contains("scripts/scratch.tmp.lua"), "pak excludes *.tmp.lua");
    Check(!pak.Contains("scripts/verify_hud.lua"), "pak excludes scripts/verify_*.lua");
    Check(!pak.Contains("data/dev_tools/secret.json"), "pak excludes dev_tools inside package_include");
    Check(!pak.Contains("data/backups/old_save.json"), "pak skips backups/ inside package_include directory");
    Check(!pak.Contains("scripts/env_only_skip.lua"), "pak excludes scripts/env_only_skip.lua via env");
    Check(!pak.Contains("assets/images/env_skip.png"), "pak excludes assets/images/env_skip.png via env");
  }

  std::cout << "[bake-exclude: trailing separator on project root still applies include/exclude]\n";
  {
    const std::string trailingPath = octarine::PathToUtf8(projDir) + "/";
    const bool ok = Game::Bake(trailingPath);
    Check(ok, "Game::Bake succeeds when project root has a trailing slash");

    AssetPak pak;
    Check(pak.Open(octarine::PathToUtf8(projDir / AssetPak::kDefaultFilename)),
          "AssetPak::Open succeeds after trailing-slash bake");
    Check(pak.Contains("data/keep.json"), "trailing-slash bake still bundles package_include data/keep.json");
    Check(!pak.Contains("assets/raw/concept.png"), "trailing-slash bake still excludes assets/raw/concept.png");
    Check(!pak.Contains("dev_tools/cheat.lua"), "trailing-slash bake still excludes dev_tools/cheat.lua");
    Check(!pak.Contains("data/dev_tools/secret.json"),
          "trailing-slash bake still excludes dev_tools inside package_include");
    Check(!pak.Contains("data/backups/old_save.json"),
          "trailing-slash bake still skips backups/ inside package_include directory");
  }

  std::filesystem::remove_all(projDir, ec);
  return octarine::test::ReportSummary("GameBakeExcludeTest");
}
