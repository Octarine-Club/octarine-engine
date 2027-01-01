// SPDX-FileCopyrightText: 2026 Octarine Club
// SPDX-License-Identifier: MIT
#include <SDL3/SDL.h>
#include <SDL3_image/SDL_image.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sol/sol.hpp>
#include <string>

#include "AssetManager/AssetHotReload.h"
#include "AssetManager/AssetManager.h"
#include "General/Utf8Path.h"
#include "TestHarness.h"

namespace {
using octarine::test::Check;
using octarine::test::CheckEq;
namespace fs = std::filesystem;

#ifndef OCTARINE_SHIPPED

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

void BumpMtime(const fs::path& file, const int seconds) {
  std::error_code ec;
  const auto cur = fs::last_write_time(file, ec);
  if (!ec) {
    fs::last_write_time(file, cur + std::chrono::seconds(seconds), ec);
  }
}

bool WriteSolidPng(const fs::path& path, const Uint8 r, const Uint8 g, const Uint8 b) {
  SDL_Surface* img = SDL_CreateSurface(8, 8, SDL_PIXELFORMAT_RGBA32);
  if (img == nullptr) {
    return false;
  }
  SDL_FillSurfaceRect(img, nullptr, SDL_MapSurfaceRGBA(img, r, g, b, 255));
  const bool ok = IMG_SavePNG(img, octarine::PathToUtf8(path).c_str());
  SDL_DestroySurface(img);
  return ok;
}

void RunAssetHotReloadTests() {
  const ScopedTempDir tmp("octarine_asset_hot_reload_test");
  const fs::path imagesDir = tmp.path / "assets" / "images";
  std::error_code ec;
  fs::create_directories(imagesDir, ec);

  const fs::path liveHero = imagesDir / "hero.png";
  Check(WriteSolidPng(liveHero, 255, 0, 0), "Wrote initial valid hero.png into temp project");

  SDL_Surface* surf = SDL_CreateSurface(64, 64, SDL_PIXELFORMAT_RGBA32);
  SDL_Renderer* swRenderer = (surf != nullptr) ? SDL_CreateSoftwareRenderer(surf) : nullptr;
  Check(surf != nullptr && swRenderer != nullptr, "Software SDL_Renderer created for AssetHotReloadTest");
  if (swRenderer == nullptr) {
    if (surf != nullptr) SDL_DestroySurface(surf);
    return;
  }

  sol::state lua;
  AssetManager assets;
  Check(assets.GetCatalog().ScanFilesystem(octarine::PathToUtf8(tmp.path), lua, std::nullopt),
        "AssetCatalog::ScanFilesystem indexed temp project");
  Check(assets.Acquire("hero", swRenderer, nullptr), "AssetManager::Acquire loaded hero texture");

  AssetHotReload hotReload;
  const std::uint64_t gen0 = assets.TextureGeneration();

  // 1. Sub-threshold dt debounces without polling or reloading.
  hotReload.Tick(assets, swRenderer, nullptr, 0.1F, 0.5F);
  CheckEq(hotReload.LastReload().totalReloads, 0, "Tick below pollSeconds debounces without reloading");

  // 2. First poll tracks resident assets with no spurious reload.
  hotReload.Tick(assets, swRenderer, nullptr, 0.5F, 0.5F);
  CheckEq(hotReload.LastReload().totalReloads, 0, "Initial tracking poll triggers 0 reloads");
  CheckEq(assets.TextureGeneration(), gen0, "TextureGeneration unchanged when file is clean");

  // 3. Modify on-disk PNG and advance mtime -> Tick triggers ReloadByPath.
  Check(WriteSolidPng(liveHero, 0, 255, 0), "Replaced hero.png with updated valid PNG bytes");
  BumpMtime(liveHero, 5);

  hotReload.Tick(assets, swRenderer, nullptr, 0.5F, 0.5F);
  CheckEq(hotReload.LastReload().totalReloads, 1, "Modified texture triggers 1 hot reload");
  Check(hotReload.LastReload().totalIdsReloaded >= 1, "Hot reload reports >= 1 reloaded id");
  Check(!hotReload.LastReload().path.empty(), "Hot reload records reloaded file path");
  Check(assets.TextureGeneration() > gen0, "TextureGeneration bumped after hot reload");
  Check(assets.GetTexture("hero") != nullptr, "Reloaded texture handle remains valid");

  // 4. Invoke ForceReloadAll while hero is resident -> increments totalReloads and bumps generation.
  const std::uint64_t genBeforeForce = assets.TextureGeneration();
  hotReload.ForceReloadAll(assets, swRenderer, nullptr);
  CheckEq(hotReload.LastReload().totalReloads, 2, "ForceReloadAll increments totalReloads");
  Check(assets.TextureGeneration() > genBeforeForce, "ForceReloadAll bumps TextureGeneration");
  Check(assets.GetTexture("hero") != nullptr, "Texture handle valid after ForceReloadAll");

  // 5. Corrupt the on-disk PNG and advance mtime -> Tick handles decode error cleanly without crashing.
  {
    std::ofstream corruptOut(liveHero, std::ios::binary | std::ios::trunc);
    corruptOut << "not a valid png file";
  }
  BumpMtime(liveHero, 5);
  hotReload.Tick(assets, swRenderer, nullptr, 0.5F, 0.5F);
  CheckEq(hotReload.LastReload().totalReloads, 2, "Malformed PNG reload does not falsely increment totalReloads");

  // 6. Restore valid PNG, re-acquire, then release -> Tick untracks removed paths cleanly.
  Check(WriteSolidPng(liveHero, 0, 0, 255), "Restored valid PNG bytes after malformed reload");
  assets.Release("hero");
  Check(assets.Acquire("hero", swRenderer, nullptr), "Re-acquired hero texture after restoring valid PNG");
  hotReload.Tick(assets, swRenderer, nullptr, 0.5F, 0.5F);
  const int reloadsBeforeRelease = hotReload.LastReload().totalReloads;
  Check(reloadsBeforeRelease >= 2, "Recovery after malformed PNG leaves reload count intact or advanced");
  assets.Release("hero");
  Check(assets.ResidentSourcePaths().empty(), "ResidentSourcePaths is empty after releasing hero");
  hotReload.Tick(assets, swRenderer, nullptr, 0.5F, 0.5F);
  CheckEq(hotReload.LastReload().totalReloads, reloadsBeforeRelease,
          "Tick after releasing all assets untracks cleanly with 0 reloads");

  assets.ClearAssets();
  SDL_DestroyRenderer(swRenderer);
  SDL_DestroySurface(surf);
}

#endif  // !OCTARINE_SHIPPED

}  // namespace

OCTARINE_TEST_SUITE(AssetHotReloadTest) {
#ifndef OCTARINE_SHIPPED
  RunAssetHotReloadTests();
#endif
  return octarine::test::ReportSummary("AssetHotReloadTest");
}
