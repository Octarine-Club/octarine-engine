// Unit checks for the asset pipeline data model + catalog. gtest-free; exit code is the number
// of failed checks (mirrors tests/LuaApiSmokeTest.cpp style). Built only when
// OCTARINE_ENABLE_TESTS=ON and registered with ctest as AssetPipelineTest.
//
// Tests the metadata default-fill rules and catalog building.
// Checks are pointed at a fixture directory.

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numbers>
#include <optional>
#include <set>
#include <sol/sol.hpp>
#include <string>
#include <utility>
#include <vector>

#include "AssetManager/AssetCatalog.h"
#include "AssetManager/AssetManager.h"
#include "AssetManager/AssetMetadata.h"
#include "AssetManager/AssetPak.h"
#include "AssetManager/AssetReference.h"
#include "AssetManager/AtlasBaker.h"
#include "AssetManager/AudioNormalizer.h"
#include "AssetManager/GlyphAtlas.h"
#include "AssetManager/SceneAssetScanner.h"
#include "AssetManager/TextureAtlasBaker.h"
#include "Game/GameConfig.h"
#include "TestBuildConfig.h"
#include "TestHarness.h"
#include "stb/stb_image_write.h"  // header-only; IMPL lives in AtlasBaker.cpp

using octarine::test::Check;

OCTARINE_TEST_SUITE(AssetPipelineTest) {
  std::cout << "[metadata] default-fill\n";

  // Texture: no sidecar value + no project default -> nearest, no atlas.
  {
    TextureMeta m;
    m.applyDefaults(std::nullopt);
    Check(m.scaleMode == ScaleMode::Nearest, "texture scaleMode defaults to nearest");
    Check(!m.atlas.has_value(), "texture atlas defaults to none");
  }
  // Texture: project default applies when the sidecar omits scaleMode.
  {
    TextureMeta m;
    m.applyDefaults(ScaleMode::Linear);
    Check(m.scaleMode == ScaleMode::Linear, "texture scaleMode inherits project default");
  }
  // Texture: an explicit sidecar value beats the project default.
  {
    TextureMeta m;
    m.scaleMode = ScaleMode::Nearest;
    m.applyDefaults(ScaleMode::Linear);
    Check(m.scaleMode == ScaleMode::Nearest, "explicit texture scaleMode beats default");
  }
  // Font: empty sizes -> { kDefaultFontSize }.
  {
    FontMeta m;
    m.applyDefaults();
    Check(m.sizes.size() == 1 && m.sizes[0] == kDefaultFontSize, "font sizes default to { 16 }");
  }
  // Font: provided sizes preserved.
  {
    FontMeta m;
    m.sizes = {5.0F, 10.0F};
    m.applyDefaults();
    Check(m.sizes.size() == 2, "font sizes preserved when provided");
  }
  // Font: explicit size entries with custom id preserved.
  {
    FontMeta m;
    m.sizes = {FontSizeEntry{"custom-id", 20.0F}, 30.0F};
    m.applyDefaults();
    Check(m.sizes.size() == 2, "font sizes with custom entry preserved");
    Check(m.sizes[0].id == "custom-id" && m.sizes[0].size == 20.0F, "custom font size id and size preserved");
    Check(!m.sizes[1].id.has_value() && m.sizes[1].size == 30.0F, "unnamed font size preserved");
  }
  // Audio: stream defaults to false (full decode).
  {
    AudioMeta m;
    m.applyDefaults();
    Check(!m.stream, "audio stream defaults to false");
  }

  std::cout << "[scale-mode] string conversion\n";
  Check(std::string(toScaleModeString(ScaleMode::Nearest)) == "nearest", "ScaleMode::Nearest -> \"nearest\"");
  Check(std::string(toScaleModeString(ScaleMode::Linear)) == "linear", "ScaleMode::Linear -> \"linear\"");
  Check(std::string(toScaleModeString(ScaleMode::PixelArt)) == "pixelart", "ScaleMode::PixelArt -> \"pixelart\"");
  Check(ParseScaleModeString("pixelart") == ScaleMode::PixelArt, "ParseScaleModeString(\"pixelart\") -> PixelArt");
  Check(ParseScaleModeString("pixel_art") == ScaleMode::PixelArt, "ParseScaleModeString(\"pixel_art\") -> PixelArt");

#ifdef ASSET_TEST_FIXTURE_DIR
  std::cout << "[catalog] build against fixture dir\n";
  {
    sol::state lua;
    lua.open_libraries(sol::lib::base, sol::lib::table);

    AssetCatalog catalog;
    // Project default = nearest; sidecars override per-file.
    const bool ok = catalog.Build(ASSET_TEST_FIXTURE_DIR, lua, std::optional<ScaleMode>(ScaleMode::Nearest));
    Check(ok, "catalog build reports no id collisions");

    // 3 textures (hero, boss, branding) + 3 fonts (main-16, title-12, title-24) + 2 audio
    // (jump default-decode, music meta.stream=true).
    Check(catalog.Size() == 8, "catalog discovered 8 entries");

    const CatalogEntry* hero = catalog.Find("hero");
    Check(hero != nullptr && hero->type == AssetType::Texture, "hero is a texture");
    Check(hero != nullptr && hero->scaleMode == ScaleMode::Linear, "hero scale_mode from sidecar (linear)");

    const CatalogEntry* boss = catalog.Find("boss");
    Check(boss != nullptr && boss->scaleMode == ScaleMode::Nearest, "boss inherits project default (nearest)");

    Check(catalog.Contains("branding"), "logo.png meta.id override -> 'branding'");
    Check(!catalog.Contains("logo"), "overridden id does not also appear under the stem");

    Check(catalog.Contains("main-16"), "main.ttf default size -> 'main-16'");
    Check(catalog.Contains("title-12") && catalog.Contains("title-24"), "title.ttf expands per size with id base");

    const CatalogEntry* jump = catalog.Find("jump");
    Check(jump != nullptr && jump->type == AssetType::Audio, "jump.wav is audio");
    Check(jump != nullptr && !jump->stream, "jump defaults to non-streaming");

    const CatalogEntry* music = catalog.Find("music");
    Check(music != nullptr && music->type == AssetType::Audio, "music.wav is audio");
    Check(music != nullptr && music->stream, "music.wav meta.stream=true propagates to catalog");
  }

  std::cout << "[catalog] font sidecar table entries + generated bake dir exclusion\n";
  {
    const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "octarine_font_sidecar_scan_test";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir / "assets" / "fonts", ec);
    std::filesystem::create_directories(tmpDir / "assets" / "atlases", ec);
    std::filesystem::create_directories(tmpDir / "_atlases", ec);
    std::filesystem::create_directories(tmpDir / "normalized", ec);

    std::ofstream(tmpDir / "assets" / "fonts" / "ui.ttf") << "stub";
    std::ofstream(tmpDir / "assets" / "fonts" / "ui.ttf.meta")
        << "return { sizes = { { id = \"ui-heading\", size = 20 }, 30 } }\n";
    std::filesystem::create_directories(tmpDir / "assets" / "maps", ec);
    std::ofstream(tmpDir / "assets" / "maps" / "world.ldtk") << "{}";
    // Generated bake artifacts and non-asset workspace dirs that must be ignored by ScanFilesystem:
    std::filesystem::create_directories(tmpDir / "build" / "verify-logs", ec);
    std::filesystem::create_directories(tmpDir / "reports", ec);
    std::filesystem::create_directories(tmpDir / "docs", ec);
    std::filesystem::create_directories(tmpDir / ".worktrees" / "old", ec);
    std::ofstream(tmpDir / "assets" / "atlases" / "ui-heading.atlas.png") << "stub";
    std::ofstream(tmpDir / "_atlases" / "packed.png") << "stub";
    std::ofstream(tmpDir / "normalized" / "sfx.wav") << "stub";
    std::ofstream(tmpDir / "build" / "verify-logs" / "shot.png") << "stub";
    std::ofstream(tmpDir / "reports" / "chart.png") << "stub";
    std::ofstream(tmpDir / "docs" / "diagram.png") << "stub";
    std::ofstream(tmpDir / ".worktrees" / "old" / "stale.png") << "stub";

    sol::state lua;
    lua.open_libraries(sol::lib::base, sol::lib::table);
    AssetCatalog catalog;
    Check(catalog.Build(tmpDir.string(), lua, std::optional<ScaleMode>(ScaleMode::Nearest)),
          "catalog builds with table-based font sizes, .ldtk tilemap, and skipped dirs present");
    Check(catalog.Size() == 3, "only the 2 font size entries + 1 tilemap are cataloged (skipped dirs ignored)");
    Check(!catalog.Contains("shot") && !catalog.Contains("chart") && !catalog.Contains("diagram") &&
              !catalog.Contains("stale"),
          "non-asset build/reports/docs/.worktrees dirs are excluded from catalog");

    // Explicit AssetScanDirs allowlist scopes scanning strictly to configured subdirectories.
    // Nested asset folders named after root-only workspace dirs (e.g. assets/sprites/cloud) must still be scanned.
    std::filesystem::create_directories(tmpDir / "assets" / "sprites" / "cloud", ec);
    std::filesystem::create_directories(tmpDir / "art", ec);
    std::filesystem::create_directories(tmpDir / "shaders", ec);
    std::ofstream(tmpDir / "assets" / "sprites" / "cloud" / "puff.png") << "stub";
    std::ofstream(tmpDir / "art" / "concept.png") << "stub";
    std::ofstream(tmpDir / "shaders" / "fx.shader.json") << "{}";
    GameConfig scopedCfg;
    scopedCfg.LoadConfig({{"Title", "ScopedTest"},
                          {"StartupScript", "game.lua"},
                          {"AssetScanDirs", "assets, assets, shaders, missing_dir, ../escape, /abs_escape"}});
    Check(scopedCfg.GetAssetScanDirs().size() == 3,
          "AssetScanDirs deduplicates entries and rejects traversal and absolute paths");
    AssetCatalog scopedCatalog;
    Check(scopedCatalog.ScanFilesystem(tmpDir.string(), lua, scopedCfg), "AssetScanDirs scan succeeds");
    Check(scopedCatalog.Contains("ui-heading") && scopedCatalog.Contains("puff") &&
              scopedCatalog.Contains("fx.shader.json") && !scopedCatalog.Contains("concept"),
          "AssetScanDirs indexes assets/ (including nested cloud/) and shaders/ while skipping art/");

    // Direct ScanFilesystem callers also enforce containment and deduplication.
    AssetCatalog directCatalog;
    Check(directCatalog.ScanFilesystem(tmpDir.string(), lua, std::optional<ScaleMode>(ScaleMode::Nearest),
                                       {"../escape", "/abs_escape", "assets", "assets"}),
          "direct ScanFilesystem rejects invalid scan dirs and deduplicates repeated entries");
    Check(directCatalog.Contains("ui-heading") && directCatalog.Contains("puff") && !directCatalog.Contains("concept"),
          "direct ScanFilesystem indexes only contained valid scan dirs");
    const CatalogEntry* heading = catalog.Find("ui-heading");
    Check(heading != nullptr && heading->type == AssetType::Font && heading->fontSize == 20.0F,
          "table font size entry uses explicit id 'ui-heading' and size 20");
    const CatalogEntry* body = catalog.Find("ui-30");
    Check(body != nullptr && body->type == AssetType::Font && body->fontSize == 30.0F,
          "numeric font size entry falls back to '<stem>-30'");
    const CatalogEntry* mapEntry = catalog.Find("world.ldtk");
    Check(mapEntry != nullptr && mapEntry->type == AssetType::Tilemap, "world.ldtk is cataloged as AssetType::Tilemap");

    const std::string tmpManifest = (tmpDir / "asset_manifest.lua").string();
    Check(catalog.WriteManifest(tmpManifest, tmpDir.string()), "WriteManifest with AssetType::Tilemap succeeds");
    AssetCatalog reloaded;
    Check(reloaded.LoadManifest(tmpManifest, lua, tmpDir.string()), "LoadManifest with AssetType::Tilemap succeeds");
    const CatalogEntry* reloadedMap = reloaded.Find("world.ldtk");
    Check(reloadedMap != nullptr && reloadedMap->type == AssetType::Tilemap,
          "AssetType::Tilemap round-trips through asset_manifest.lua");

    std::filesystem::remove_all(tmpDir, ec);
  }

  std::cout << "[manifest] baked manifest matches the directory scan\n";
  {
    sol::state lua;
    lua.open_libraries(sol::lib::base, sol::lib::table);

    // Scan the fixture, bake it to a manifest, then reload from that manifest re-rooted against the
    // same base. The two catalogs must be entry-for-entry identical (scan/manifest parity).
    AssetCatalog scanned;
    scanned.Build(ASSET_TEST_FIXTURE_DIR, lua, std::optional<ScaleMode>(ScaleMode::Nearest));
    Check(!scanned.IsFromManifest(), "directory scan does not report manifest origin");

    const std::string manifestPath =
        (std::filesystem::temp_directory_path() / "octarine_test_asset_manifest.lua").string();
    Check(scanned.WriteManifest(manifestPath, ASSET_TEST_FIXTURE_DIR), "WriteManifest succeeds");

    AssetCatalog loaded;
    sol::state lua2;
    lua2.open_libraries(sol::lib::base, sol::lib::table);
    Check(loaded.LoadManifest(manifestPath, lua2, ASSET_TEST_FIXTURE_DIR), "LoadManifest succeeds");
    Check(loaded.IsFromManifest(), "manifest load reports manifest origin");
    Check(loaded.Size() == scanned.Size(), "manifest entry count matches the scan");

    bool parity = true;
    for (const auto& [id, want] : scanned.Entries()) {
      const CatalogEntry* got = loaded.Find(id);
      if (got == nullptr || got->type != want.type || got->fullPath != want.fullPath ||
          got->scaleMode != want.scaleMode || got->atlas != want.atlas || got->fontSize != want.fontSize ||
          got->stream != want.stream) {
        parity = false;
        std::cerr << "    mismatch on id '" << id << "'\n";
      }
    }
    Check(parity, "every manifest entry matches its scanned counterpart");

    // Reloading a baked manifest must retain explicit per-texture scale_mode choices so
    // project-wide DefaultScalingMode=pixelart cannot overwrite explicit nearest tilesets.
    AssetCatalog withExplicitNearest = loaded;
    withExplicitNearest.UpdateDefaultScaleMode(ScaleMode::PixelArt);
    const CatalogEntry* heroAfterDefault = withExplicitNearest.Find("hero");
    const CatalogEntry* bossAfterDefault = withExplicitNearest.Find("boss");
    Check(heroAfterDefault != nullptr && heroAfterDefault->hasExplicitScaleMode &&
              heroAfterDefault->scaleMode == ScaleMode::Linear,
          "manifest preserves explicit sidecar scale_mode across UpdateDefaultScaleMode(pixelart)");
    Check(bossAfterDefault != nullptr && !bossAfterDefault->hasExplicitScaleMode &&
              bossAfterDefault->scaleMode == ScaleMode::PixelArt,
          "manifest allows non-explicit textures to adopt UpdateDefaultScaleMode(pixelart)");

    std::error_code ec;
    std::filesystem::remove(manifestPath, ec);
  }

  std::cout << "[manifest] explicit scale_mode=nearest survives manifest under pixelart default\n";
  {
    const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "octarine_explicit_nearest_manifest";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir / "sprites", ec);
    std::ofstream(tmpDir / "sprites" / "tileset.png") << "stub";
    std::ofstream(tmpDir / "sprites" / "tileset.png.meta") << "return { scale_mode = \"nearest\" }\n";
    std::ofstream(tmpDir / "sprites" / "char.png") << "stub";

    sol::state lua;
    lua.open_libraries(sol::lib::base, sol::lib::table);
    AssetCatalog scanned;
    Check(scanned.Build(tmpDir.string(), lua, std::optional<ScaleMode>(ScaleMode::PixelArt)),
          "scan with PixelArt default succeeds");
    const std::string manifestPath = (tmpDir / "asset_manifest.lua").string();
    Check(scanned.WriteManifest(manifestPath, tmpDir.string()), "WriteManifest preserves explicit nearest");

    AssetCatalog reloaded;
    sol::state lua2;
    lua2.open_libraries(sol::lib::base, sol::lib::table);
    Check(reloaded.LoadManifest(manifestPath, lua2, tmpDir.string()), "LoadManifest succeeds");
    reloaded.UpdateDefaultScaleMode(ScaleMode::PixelArt);

    const CatalogEntry* tileset = reloaded.Find("tileset");
    const CatalogEntry* ch = reloaded.Find("char");
    Check(tileset != nullptr && tileset->hasExplicitScaleMode && tileset->scaleMode == ScaleMode::Nearest,
          "explicit scale_mode='nearest' preserved after LoadManifest + UpdateDefaultScaleMode(pixelart)");
    Check(ch != nullptr && !ch->hasExplicitScaleMode && ch->scaleMode == ScaleMode::PixelArt,
          "unspecified texture stays PixelArt");

    std::filesystem::remove_all(tmpDir, ec);
  }

  std::cout << "[atlas] TextureAtlasBaker preserves common explicit scale_mode=nearest under pixelart default\n";
  {
    const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "octarine_atlas_scale_mode_test";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir / "sprites", ec);

    std::vector<unsigned char> px(std::size_t{4} * 4 * 4, 255);
    Check(stbi_write_png((tmpDir / "sprites" / "a.png").string().c_str(), 4, 4, 4, px.data(), 16) != 0 &&
              stbi_write_png((tmpDir / "sprites" / "b.png").string().c_str(), 4, 4, 4, px.data(), 16) != 0,
          "atlas source PNGs written");
    std::ofstream(tmpDir / "sprites" / "a.png.meta") << "return { atlas = \"ui\", scale_mode = \"nearest\" }\n";
    std::ofstream(tmpDir / "sprites" / "b.png.meta") << "return { atlas = \"ui\", scale_mode = \"nearest\" }\n";

    sol::state lua;
    lua.open_libraries(sol::lib::base, sol::lib::table);
    AssetCatalog catalog;
    Check(catalog.Build(tmpDir.string(), lua, std::optional<ScaleMode>(ScaleMode::PixelArt)),
          "catalog builds with explicit nearest atlas members under pixelart default");
    Check(TextureAtlasBaker{}.Run(catalog, tmpDir.string()), "TextureAtlasBaker::Run succeeds");

    const CatalogEntry* atlasEntry = catalog.Find("__atlas_ui");
    Check(atlasEntry != nullptr && atlasEntry->hasExplicitScaleMode && atlasEntry->scaleMode == ScaleMode::Nearest,
          "baked __atlas_ui preserves common explicit scale_mode=nearest instead of falling back to pixelart");

    // Corrupt PNG member fails TextureAtlasBaker::Run cleanly.
    std::ofstream(tmpDir / "sprites" / "corrupt.png", std::ios::binary) << "not_a_valid_png";
    std::ofstream(tmpDir / "sprites" / "corrupt.png.meta") << "return { atlas = \"bad_ui\" }\n";
    AssetCatalog badCatalog;
    Check(badCatalog.Build(tmpDir.string(), lua, std::nullopt), "catalog builds with corrupt PNG member");
    Check(!TextureAtlasBaker{}.Run(badCatalog, tmpDir.string()),
          "TextureAtlasBaker::Run rejects corrupt PNG atlas member");

    std::filesystem::remove_all(tmpDir, ec);
  }
#else
  std::cerr << "  WARN ASSET_TEST_FIXTURE_DIR not defined; skipping catalog build checks\n";
#endif

  std::cout << "[scanner] scene dependency collection\n";
  {
    sol::state lua;
    lua.open_libraries(sol::lib::base);
    const auto scene = lua.script(R"lua(
      return {
        tilemap = { texture_asset_id = "tilemap-tex" },
        preload = { "bullet-tex", "spawn-font-10" },
        entities = {
          {
            components = {
              sprite = { texture_asset_id = "player-tex" },
              audio_source = { clip_id = "engine-hum" },
            },
            entities = {
              { components = { text_label = { font_id = "hud-font" } } },
              { components = { sprite = { texture_asset_id = "player-tex" } } },  -- dup
            },
          },
          { components = { sprite = { texture_asset_id = "enemy-tex" } } },
        },
      }
    )lua");

    const auto ids = SceneAssetScanner::Collect(scene);
    Check(ids.count("tilemap-tex") == 1, "scanner picks up tilemap texture");
    Check(ids.count("bullet-tex") == 1 && ids.count("spawn-font-10") == 1, "scanner unions the preload list");
    Check(ids.count("player-tex") == 1, "scanner reads nested sprite texture_asset_id");
    Check(ids.count("enemy-tex") == 1, "scanner reads sibling-entity sprite");
    Check(ids.count("engine-hum") == 1, "scanner reads audio_source clip_id");
    Check(ids.count("hud-font") == 1, "scanner reads text_label font_id");
    Check(ids.size() == 7, "scanner dedupes repeated ids (7 unique)");
  }

  std::cout << "[scanner + store + atlas] TextureStore::Clear gen, atlas Reload/ScaleMode, and LDtk scanner deps\n";
  {
    SDL_Init(0);
    SDL_Surface* surf = SDL_CreateSurface(32, 32, SDL_PIXELFORMAT_RGBA32);
    SDL_Renderer* sdlRenderer = surf != nullptr ? SDL_CreateSoftwareRenderer(surf) : nullptr;
    Check(sdlRenderer != nullptr, "software renderer for TextureStore::Clear & atlas Reload checks");

    const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "octarine_rnd_pipeline_checks";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir / "sprites", ec);
    std::filesystem::create_directories(tmpDir / "maps" / "sub", ec);

    std::vector<unsigned char> px(std::size_t{8} * 8 * 4, 255);
    Check(stbi_write_png((tmpDir / "sprites" / "tiles_a.png").string().c_str(), 8, 8, 4, px.data(), 32) != 0 &&
              stbi_write_png((tmpDir / "sprites" / "tiles_b.png").string().c_str(), 8, 8, 4, px.data(), 32) != 0,
          "wrote PNGs for atlas reload & scanner test");
    std::ofstream(tmpDir / "sprites" / "tiles_a.png.meta") << "return { atlas = \"grp\", scale_mode = \"linear\" }\n";
    std::ofstream(tmpDir / "sprites" / "tiles_b.png.meta") << "return { atlas = \"grp\", scale_mode = \"linear\" }\n";

    std::ofstream(tmpDir / "maps" / "sub" / "Room_0.ldtkl")
        << R"JSON({ "identifier": "Room_0", "layerInstances": [] })JSON";
    std::ofstream(tmpDir / "maps" / "dungeon.ldtk") << R"JSON({
      "defs": {
        "tilesets": [
          { "uid": 1, "identifier": "tiles_a", "relPath": "../sprites/tiles_a.png" }
        ]
      },
      "levels": [
        { "identifier": "Room_0", "externalRelPath": "sub/Room_0.ldtkl", "layerInstances": null }
      ]
    })JSON";

    if (sdlRenderer != nullptr) {
      TextureStore ts;
      const std::string pA = (tmpDir / "sprites" / "tiles_a.png").string();
      Check(ts.Add(sdlRenderer, "tiles_a", SDL_IOFromFile(pA.c_str(), "rb"), pA) != nullptr, "TextureStore::Add ok");

      // Indexed-palette images must be expanded to non-indexed RGBA32 at upload time so custom
      // GPU fragment shaders sample RGBA rather than raw R8 palette indices.
      const std::string pIdx = (tmpDir / "sprites" / "indexed_tiles.bmp").string();
      SDL_Surface* idxSurf = SDL_CreateSurface(8, 8, SDL_PIXELFORMAT_INDEX8);
      if (idxSurf != nullptr) {
        SDL_Palette* pal = SDL_CreateSurfacePalette(idxSurf);
        if (pal != nullptr) {
          const SDL_Color colors[2] = {{0, 0, 0, 0}, {255, 0, 0, 255}};
          SDL_SetPaletteColors(pal, colors, 0, 2);
        }
        std::memset(idxSurf->pixels, 1, static_cast<std::size_t>(idxSurf->pitch) * 8U);
        Check(SDL_SaveBMP(idxSurf, pIdx.c_str()), "saved INDEX8 BMP for TextureStore conversion test");
        SDL_DestroySurface(idxSurf);
      }
      SDL_Texture* idxTex = ts.Add(sdlRenderer, "indexed_tiles", SDL_IOFromFile(pIdx.c_str(), "rb"), pIdx);
      Check(idxTex != nullptr, "TextureStore::Add converts INDEX8 BMP cleanly");
      if (idxTex != nullptr) {
        const auto texFmt = static_cast<SDL_PixelFormat>(SDL_GetNumberProperty(
            SDL_GetTextureProperties(idxTex), SDL_PROP_TEXTURE_FORMAT_NUMBER, SDL_PIXELFORMAT_UNKNOWN));
        const bool isIndexed = SDL_ISPIXELFORMAT_INDEXED(texFmt);
        Check(!isIndexed, "uploaded TextureStore texture is non-indexed RGBA");
      }

      const std::uint64_t genBeforeClear = ts.Generation();
      ts.Clear();
      Check(ts.Generation() == genBeforeClear + 1, "TextureStore::Clear increments generation_ (ENG-RND-03)");

      sol::state lua;
      lua.open_libraries(sol::lib::base, sol::lib::table);
      AssetManager am;
      Check(am.GetCatalog().Build(tmpDir.string(), lua, std::optional<ScaleMode>(ScaleMode::Linear), false),
            "catalog built for atlas reload + LDtk scanner");
      Check(TextureAtlasBaker{}.Run(am.GetCatalog(), tmpDir.string()), "TextureAtlasBaker packed grp atlas");

      Check(am.Acquire("tiles_a", sdlRenderer, nullptr), "Acquire atlas-packed member tiles_a");
      Check(am.SetTextureScaleMode("tiles_a", ScaleMode::Nearest),
            "AssetManager::SetTextureScaleMode succeeds on atlas-packed member id");
      SDL_ScaleMode modeOut = SDL_SCALEMODE_INVALID;
      Check(SDL_GetTextureScaleMode(am.GetTexture("tiles_a"), &modeOut) && modeOut == SDL_SCALEMODE_NEAREST,
            "backing atlas SDL_Texture* scale mode updated to Nearest via member id");

      const std::uint64_t genBeforeReload = am.TextureGeneration();
      Check(am.Reload("tiles_a", sdlRenderer, nullptr), "AssetManager::Reload succeeds on atlas-packed member id");
      Check(am.TextureGeneration() > genBeforeReload, "Reload on atlas-packed member bumps TextureGeneration");
      Check(am.RefCount("tiles_a") == 1, "Reload on atlas-packed member preserves member refcount");

      lua_State* L = lua.lua_state();
      lua_pushlightuserdata(L, &am);
      lua_setfield(L, LUA_REGISTRYINDEX, "octarine_assets");
      const sol::table ldtkScene = lua.script(R"lua(
        return {
          tilemap = { ldtk = "maps/dungeon.ldtk" },
          entities = {},
        }
      )lua");
      const auto scannedIds = SceneAssetScanner::Collect(ldtkScene);
      Check(scannedIds.count("dungeon.ldtk") == 1, "SceneAssetScanner collects .ldtk catalog entry");
      Check(scannedIds.count("Room_0.ldtkl") == 1, "SceneAssetScanner collects external .ldtkl dependency");
      Check(scannedIds.count("tiles_a") == 1, "SceneAssetScanner collects LDtk tileset texture dependency");

      am.Release("tiles_a");
      SDL_DestroyRenderer(sdlRenderer);
    }
    SDL_DestroySurface(surf);
    std::filesystem::remove_all(tmpDir, ec);
    SDL_Quit();
  }

#ifdef ASSET_TEST_FIXTURE_DIR
  std::cout << "[validation] reference checks against catalog\n";
  {
    sol::state lua;
    lua.open_libraries(sol::lib::base, sol::lib::table);

    AssetManager am;
    am.GetCatalog().Build(ASSET_TEST_FIXTURE_DIR, lua, std::optional<ScaleMode>(ScaleMode::Nearest));

    const std::vector<AssetReference> refs = {
        {"hero", "entity 'A' sprite.texture_asset_id"},  // valid
        {"main-16", "entity 'B' text_label.font_id"},    // valid
        {"nope", "entity 'C' sprite.texture_asset_id"},  // missing from catalog
    };
    Check(am.Validate(refs) == 1, "validation flags exactly the one unknown id");

    const std::vector<AssetReference> clean = {{"hero", "x"}, {"branding", "y"}};
    Check(am.Validate(clean) == 0, "validation passes a clean reference set");

    // Refcount accounting on the no-load paths (real SDL loads need a renderer + real files, so
    // those are exercised by the runtime scene-swap check, not here).
    Check(am.RefCount("hero") == 0, "untracked id starts at refcount 0");
    Check(!am.Acquire("totally-missing-id", nullptr, nullptr), "Acquire of an unknown id fails");
    Check(am.RefCount("totally-missing-id") == 0, "failed Acquire leaves no refcount entry");
    am.Release("never-acquired");  // must be a safe no-op
    Check(am.RefCount("never-acquired") == 0, "Release of an untracked id is a no-op");
  }

  std::cout << "[assets-table] id proxy raises on typo\n";
  {
    sol::state lua;
    lua.open_libraries(sol::lib::base, sol::lib::table);

    AssetCatalog catalog;
    catalog.Build(ASSET_TEST_FIXTURE_DIR, lua, std::optional<ScaleMode>(ScaleMode::Nearest));
    catalog.InstallLuaIdTable(lua);

    const sol::protected_function_result good = lua.safe_script("return assets.hero", sol::script_pass_on_error);
    Check(good.valid() && good.get<std::string>() == "hero", "assets.hero resolves to its id");

    const sol::protected_function_result bad =
        lua.safe_script("return assets.definitely_missing", sol::script_pass_on_error);
    Check(!bad.valid(), "assets.<unknown> raises instead of returning nil");
  }
#endif

  std::cout << "[pak] round-trip pack/open via fixture catalog\n";
  {
    // SDL needed for SDL_LoadFile / SDL_IOFromConstMem during Open/OpenIO.
    SDL_Init(0);

    sol::state lua;
    lua.open_libraries(sol::lib::base, sol::lib::table);

    AssetCatalog catalog;
    catalog.Build(ASSET_TEST_FIXTURE_DIR, lua, std::optional<ScaleMode>(ScaleMode::Nearest));
    Check(catalog.Size() > 0, "pak round-trip: fixture catalog has entries");

    const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "octarine_asset_pak_test";
    std::error_code ec;
    std::filesystem::create_directories(tmpDir, ec);
    const std::string pakPath = (tmpDir / "asset_bundle.pak").string();

    const bool packed = AssetPak::Pack(catalog, pakPath, ASSET_TEST_FIXTURE_DIR);
    Check(packed, "AssetPak::Pack succeeds");

    AssetPak pak;
    Check(pak.Open(pakPath), "AssetPak::Open succeeds on freshly packed file");
    // The pak dedupes by source file: a font that appears in the catalog at multiple sizes
    // shares one underlying file + one pak entry. Compare against unique fullPath count, not
    // raw catalog.Size().
    std::set<std::string> uniqueFullPaths;
    for (const auto& [id, entry] : catalog.Entries()) {
      uniqueFullPaths.insert(entry.fullPath);
    }
    Check(pak.Size() == uniqueFullPaths.size(), "pak entry count matches unique source-file count");

    // Byte-compare every entry: read original file off disk, fetch the pak slice via OpenIO,
    // confirm length + contents match. Proves the offset/size TOC + memory-mapped slice
    // serve the same bytes the loose tree would have.
    int compared = 0;
    int mismatch = 0;
    for (const auto& [id, entry] : catalog.Entries()) {
      const std::filesystem::path rel = std::filesystem::relative(std::filesystem::path(entry.fullPath),
                                                                  std::filesystem::path(ASSET_TEST_FIXTURE_DIR));
      const std::string relStr = rel.generic_string();

      std::ifstream src(entry.fullPath, std::ios::binary);
      const std::vector<char> srcBytes((std::istreambuf_iterator<char>(src)), std::istreambuf_iterator<char>());

      SDL_IOStream* io = pak.OpenIO(relStr);
      if (io == nullptr) {
        ++mismatch;
        continue;
      }
      std::vector<char> pakBytes(srcBytes.size());
      const size_t got = SDL_ReadIO(io, pakBytes.data(), pakBytes.size());
      SDL_CloseIO(io);
      if (got != srcBytes.size() || std::memcmp(pakBytes.data(), srcBytes.data(), got) != 0) {
        ++mismatch;
      }
      ++compared;
    }
    Check(std::cmp_equal(compared, catalog.Size()), "every catalog entry resolves through the pak");
    Check(mismatch == 0, "every pak entry's bytes match the source file exactly");

    std::filesystem::remove_all(tmpDir, ec);
    SDL_Quit();
  }

  std::cout << "[glyph atlas] synthetic Lua + PNG round-trip\n";
  {
    // AtlasBaker against a real TTF is exercised by the bake smoke against
    // Octarine-Engine-Example in CI — the fixture font under tests/fixtures/assets/fonts/
    // is a stub ASCII placeholder, not a real face. Here we test only the GlyphAtlas loader
    // shape: a synthetic 4×4 RGBA PNG + a hand-rolled metrics Lua file should round-trip
    // through `GlyphAtlas::Load` cleanly.
    SDL_Init(0);

    const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "octarine_atlas_synthetic_test";
    std::error_code ec;
    std::filesystem::create_directories(tmpDir, ec);
    const std::string pngPath = (tmpDir / "synth.atlas.png").string();
    const std::string luaPath = (tmpDir / "synth.atlas.lua").string();

    // 4×4 fully-opaque white via stbi_write — easier than handcrafting a PNG byte stream.
    {
      std::vector<unsigned char> pixels(std::size_t{4} * 4 * 4, 255);
      Check(stbi_write_png(pngPath.c_str(), 4, 4, 4, pixels.data(), 16) != 0,
            "synthetic 4x4 atlas PNG written via stbi_write_png");
    }
    {
      std::ofstream lua(luaPath);
      lua << "return {\n"
          << "  size = 16,\n  atlas_width = 4,\n  atlas_height = 4,\n  line_skip = 16,\n"
          << "  glyphs = {\n"
          << "    [65] = { x=0, y=0, w=4, h=4, advance=5, minx=0, miny=0 },\n"
          << "  },\n}\n";
    }

    GlyphAtlas atlas;
    Check(atlas.Load(pngPath, luaPath), "GlyphAtlas::Load round-trips synthetic atlas");
    Check(atlas.IsLoaded(), "GlyphAtlas::IsLoaded true after Load");
    Check(atlas.Size() == 1, "synthetic atlas reports exactly one glyph");
    Check(atlas.Contains(static_cast<std::uint32_t>('A')), "synthetic atlas contains 'A'");
    Check(!atlas.Contains(static_cast<std::uint32_t>('B')), "synthetic atlas correctly excludes 'B'");
    Check(atlas.AtlasWidth() == 4 && atlas.AtlasHeight() == 4, "synthetic atlas reports 4x4 dims");
    Check(atlas.LineSkip() == 16, "synthetic atlas reports line_skip=16");

    const GlyphAtlas::Glyph* gA = atlas.Find(static_cast<std::uint32_t>('A'));
    Check(gA != nullptr && gA->advance == 5.0F, "'A' glyph advance round-trips");

    // Stream-based load test (verifies AssetPak in-memory resolution)
    GlyphAtlas atlasFromStream;
    SDL_IOStream* pngIo = SDL_IOFromFile(pngPath.c_str(), "rb");
    SDL_IOStream* luaIo = SDL_IOFromFile(luaPath.c_str(), "rb");
    Check(atlasFromStream.Load(pngIo, luaIo, "synthetic.png", "synthetic.lua"),
          "GlyphAtlas::Load accepts SDL_IOStream pairs (asset_bundle.pak compatibility)");
    Check(atlasFromStream.IsLoaded() && atlasFromStream.Size() == 1, "stream-loaded atlas is loaded with 1 glyph");

    // Legacy Lua 5.4 atlas metadata chunk is rejected by GlyphAtlas::Load
    {
      const std::string badLuaPath = (tmpDir / "legacy_atlas.lua").string();
      {
        std::ofstream badLua(badLuaPath, std::ios::binary);
        badLua.write("\x1BOCT\x54\x00\x19\x93\r\n\x1A\n123456789012345678901234567890", 42);
      }
      GlyphAtlas badAtlas;
      Check(!badAtlas.Load(pngPath, badLuaPath), "GlyphAtlas::Load rejects legacy \\x1bOCT\\x54 metadata");
    }

    // AtlasBaker's DefaultAsciiPrintable helper is independent of TTF availability.
    const auto cps = AtlasBaker::DefaultAsciiPrintable();
    Check(cps.size() == 95, "DefaultAsciiPrintable returns 95 codepoints (0x20..0x7E)");
    Check(cps.front() == 0x20 && cps.back() == 0x7E, "DefaultAsciiPrintable spans space..tilde");

    std::filesystem::remove_all(tmpDir, ec);
    SDL_Quit();
  }

  std::cout << "[audio normalize] BS.1770 measure + gain round-trip\n";
  {
    // Synthesize 2 seconds of a quiet 1 kHz sine wave (amplitude 0.1 in [-1,1], 48 kHz mono),
    // measure its loudness, normalize to -16 LUFS, measure again. The bake step writes WAVs
    // via AudioNormalizer's same path, so this exercises ReadWav/WriteWav + the full BS.1770
    // chain end-to-end.
    const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "octarine_audio_norm_test";
    std::error_code ec;
    std::filesystem::create_directories(tmpDir, ec);
    const std::string srcPath = (tmpDir / "quiet_tone.wav").string();
    const std::string dstPath = (tmpDir / "normalized.wav").string();

    {
      constexpr std::uint32_t sampleRate = 48000;
      constexpr std::uint32_t frames = sampleRate * 2;  // 2 seconds
      constexpr double amplitude = 0.1;
      constexpr double freq = 1000.0;
      std::vector<std::int16_t> samples(frames);
      for (std::uint32_t i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / sampleRate;
        const double v = amplitude * std::sin(2.0 * std::numbers::pi * freq * t);
        samples[i] = static_cast<std::int16_t>(std::lrint(v * 32767.0));
      }
      // Hand-rolled minimal WAV writer mirroring AudioNormalizer's expected shape.
      std::ofstream f(srcPath, std::ios::binary);
      const auto dataBytes = static_cast<std::uint32_t>(samples.size() * 2);
      const std::uint32_t fileSize = 36 + dataBytes;
      const std::uint16_t numChannels = 1;
      const std::uint16_t bitsPerSample = 16;
      const std::uint16_t blockAlign = numChannels * (bitsPerSample / 8);
      const std::uint32_t byteRate = sampleRate * blockAlign;
      const std::uint16_t audioFormat = 1;
      const std::uint32_t fmtSize = 16;
      f.write("RIFF", 4);
      f.write(reinterpret_cast<const char*>(&fileSize), 4);
      f.write("WAVE", 4);
      f.write("fmt ", 4);
      f.write(reinterpret_cast<const char*>(&fmtSize), 4);
      f.write(reinterpret_cast<const char*>(&audioFormat), 2);
      f.write(reinterpret_cast<const char*>(&numChannels), 2);
      f.write(reinterpret_cast<const char*>(&sampleRate), 4);
      f.write(reinterpret_cast<const char*>(&byteRate), 4);
      f.write(reinterpret_cast<const char*>(&blockAlign), 2);
      f.write(reinterpret_cast<const char*>(&bitsPerSample), 2);
      f.write("data", 4);
      f.write(reinterpret_cast<const char*>(&dataBytes), 4);
      f.write(reinterpret_cast<const char*>(samples.data()), dataBytes);
    }

    const double preLufs = AudioNormalizer::MeasureWavLufs(srcPath);
    Check(std::isfinite(preLufs), "BS.1770 measures synthetic quiet sine to a finite LUFS");
    Check(preLufs < -20.0, "synthetic quiet sine measures well below -20 LUFS");

    const double targetLufs = -16.0;
    Check(AudioNormalizer::NormalizeWav(srcPath, dstPath, targetLufs),
          "AudioNormalizer::NormalizeWav writes the normalized WAV");

    const double postLufs = AudioNormalizer::MeasureWavLufs(dstPath);
    Check(std::isfinite(postLufs), "normalized output measures to a finite LUFS");
    Check(std::abs(postLufs - targetLufs) < 1.0, "normalized output lands within 1 LU of the -16 LUFS target");

    // Error paths: missing file, short header, non-PCM, non-16-bit, >2ch, no data chunk, short data, unwritable dst.
    Check(std::isnan(AudioNormalizer::MeasureWavLufs((tmpDir / "does_not_exist.wav").string())),
          "MeasureWavLufs rejects missing file");
    {
      const std::string shortHdr = (tmpDir / "short_hdr.wav").string();
      std::ofstream f(shortHdr, std::ios::binary);
      f.write("RIFF1234", 8);
      f.close();
      Check(std::isnan(AudioNormalizer::MeasureWavLufs(shortHdr)), "MeasureWavLufs rejects short header");
    }
    auto writeBadWav = [&](const std::string& name, const std::uint16_t fmt, const std::uint16_t ch,
                           const std::uint16_t bps, const std::uint32_t fmtSz, const bool includeData,
                           const bool truncateData) {
      const std::string p = (tmpDir / name).string();
      std::ofstream f(p, std::ios::binary);
      const std::uint32_t fs = 36U;
      const std::uint32_t sr = 48000U;
      const std::uint32_t br = sr * ch * (bps / 8U);
      const auto ba = static_cast<std::uint16_t>(ch * (bps / 8U));
      f.write("RIFF", 4);
      f.write(reinterpret_cast<const char*>(&fs), 4);
      f.write("WAVEfmt ", 8);
      f.write(reinterpret_cast<const char*>(&fmtSz), 4);
      f.write(reinterpret_cast<const char*>(&fmt), 2);
      f.write(reinterpret_cast<const char*>(&ch), 2);
      f.write(reinterpret_cast<const char*>(&sr), 4);
      f.write(reinterpret_cast<const char*>(&br), 4);
      f.write(reinterpret_cast<const char*>(&ba), 2);
      f.write(reinterpret_cast<const char*>(&bps), 2);
      if (fmtSz > 16U) {
        const std::vector<char> pad(fmtSz - 16U, 0);
        f.write(pad.data(), static_cast<std::streamsize>(pad.size()));
      }
      if (includeData) {
        const std::uint32_t listSz = 4U;
        f.write("LIST", 4);
        f.write(reinterpret_cast<const char*>(&listSz), 4);
        f.write("INFO", 4);
        const std::uint32_t dsz = truncateData ? 64U : 4U;
        f.write("data", 4);
        f.write(reinterpret_cast<const char*>(&dsz), 4);
        f.write("\x00\x00\x00\x00", 4);
      }
      return p;
    };
    Check(std::isnan(AudioNormalizer::MeasureWavLufs(writeBadWav("nonpcm.wav", 3, 1, 16, 16, true, false))),
          "MeasureWavLufs rejects non-PCM WAV");
    Check(std::isnan(AudioNormalizer::MeasureWavLufs(writeBadWav("8bit.wav", 1, 1, 8, 16, true, false))),
          "MeasureWavLufs rejects 8-bit WAV");
    Check(std::isnan(AudioNormalizer::MeasureWavLufs(writeBadWav("4ch.wav", 1, 4, 16, 16, true, false))),
          "MeasureWavLufs rejects 4-channel WAV");
    Check(std::isnan(AudioNormalizer::MeasureWavLufs(writeBadWav("nodata.wav", 1, 1, 16, 18, false, false))),
          "MeasureWavLufs rejects WAV without data chunk");
    Check(std::isnan(AudioNormalizer::MeasureWavLufs(writeBadWav("shortdata.wav", 1, 1, 16, 16, true, true))),
          "MeasureWavLufs rejects WAV with truncated data chunk");
    {
      const std::string hugeData = writeBadWav("hugedata.wav", 1, 1, 16, 16, false, false);
      std::ofstream f(hugeData, std::ios::binary | std::ios::app);
      const std::uint32_t hugeSz = 300U * 1024U * 1024U;
      f.write("data", 4);
      f.write(reinterpret_cast<const char*>(&hugeSz), 4);
      f.close();
      Check(std::isnan(AudioNormalizer::MeasureWavLufs(hugeData)),
            "MeasureWavLufs rejects WAV claiming >256 MiB data chunk");
    }
    Check(!AudioNormalizer::NormalizeWav(srcPath, (tmpDir / "no_such_dir" / "out.wav").string(), targetLufs),
          "NormalizeWav returns false when destination path cannot be opened");

    std::filesystem::remove_all(tmpDir, ec);
  }

  std::cout << "[catalog] AssetCatalog::Rescan discovers new files and respects manifest mode\n";
  {
    const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "octarine_catalog_rescan_test";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir / "assets" / "sprites", ec);
    std::filesystem::create_directories(tmpDir / "ignored", ec);
    std::ofstream(tmpDir / "assets" / "sprites" / "initial.png") << "stub";
    std::ofstream(tmpDir / "ignored" / "skip.png") << "stub";

    sol::state lua;
    lua.open_libraries(sol::lib::base, sol::lib::table);

    AssetCatalog catalog;
    Check(!catalog.Rescan(lua), "Rescan returns false before initial ScanFilesystem");
    Check(catalog.ScanFilesystem(tmpDir.string(), lua, std::optional<ScaleMode>(ScaleMode::Nearest), {"assets"}),
          "initial ScanFilesystem with scanDirs succeeds");
    Check(catalog.Contains("initial") && !catalog.Contains("skip"), "initial scan honors scanDirs");

    std::ofstream(tmpDir / "assets" / "sprites" / "added_later.png") << "stub";
    Check(catalog.Rescan(lua), "Rescan succeeds after adding new file");
    Check(catalog.Contains("initial") && catalog.Contains("added_later") && !catalog.Contains("skip"),
          "Rescan discovers newly added file while preserving scanDirs");

    const std::string manifestPath = (tmpDir / "asset_manifest.lua").string();
    Check(catalog.WriteManifest(manifestPath, tmpDir.string()), "WriteManifest succeeds for rescan manifest guard");
    AssetCatalog manifestCatalog;
    Check(manifestCatalog.LoadManifest(manifestPath, lua, tmpDir.string()), "LoadManifest succeeds");
    Check(!manifestCatalog.Rescan(lua), "Rescan returns false on manifest-backed catalog");
    Check(manifestCatalog.Contains("added_later"), "manifest catalog retains entries after rejected Rescan");

    std::filesystem::remove_all(tmpDir, ec);
  }

  return octarine::test::ReportSummary("Asset pipeline test");
}
