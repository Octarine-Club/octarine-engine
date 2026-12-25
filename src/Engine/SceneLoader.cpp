#include "Engine/SceneLoader.h"

#include <SDL3_mixer/SDL_mixer.h>

#include <algorithm>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "AssetManager/AssetManager.h"
#include "AssetManager/SceneAssetScanner.h"
#include "AssetManager/SdlFileReader.h"
#include "Audio/AudioTrackCache.h"
#include "Crypto/LuaProtect.h"
#include "Debug/DebugMenuRegistry.h"
#include "ECS/Registry.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "General/Logger.h"
#include "Lua/HotReload/ScriptHotReload.h"
#include "Lua/LuaEntityLoader.h"
#include "Renderer/MaterialRegistry.h"
#include "Renderer/RenderQueue.h"
#include "Renderer/SpriteRenderCache.h"
#include "Systems/AudioSystem.h"
#include "Systems/CameraFollowSystem.h"
#include "Systems/InputSystem.h"
#include "Systems/ParticleSimulationSystem.h"
#include "Systems/RenderTextSystem.h"
#include "Systems/TilemapSystem.h"
#include "UI/UIRuntime.h"

void SceneLoader::RequestLoadScene(const std::string& scenePath) {
  if (scenePath.empty()) {
    Logger::Warn("RequestLoadScene called with empty path.");
    return;
  }
  // Deferred path: in-frame callers (e.g. UIButton on_click) queue the swap so the frame loop
  // flushes it before systems run (FlushPendingSceneLoad). Last request within a frame wins.
  // Before deferral is armed (bake and initial startup), the swap runs immediately.
  if (deferred_swaps_) {
    has_pending_stop_ = false;
    pending_scene_path_ = scenePath;
    has_pending_scene_ = true;
    return;
  }
  LoadScene(scenePath);
}

void SceneLoader::FlushPendingSceneLoad() {
  // First flush also arms deferral: the startup script's initial load ran before any frame
  // (deferred_swaps_ still false) so it took effect immediately; from here, in-frame load_scene
  // and stop_scene calls queue instead. Bake never reaches a frame loop, so its loads stay immediate.
  deferred_swaps_ = true;
  if (has_pending_stop_) {
    has_pending_stop_ = false;
    stopSceneImmediate();
  }
  if (!has_pending_scene_) return;
  has_pending_scene_ = false;
  const std::string path = std::move(pending_scene_path_);
  pending_scene_path_.clear();
  LoadScene(path);
}

// Coordinates sequential scene asset acquisition, entity spawning, and old-scene teardown.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
void SceneLoader::LoadScene(const std::string& scenePath) {
  if (scenePath.empty()) {
    Logger::Warn("LoadScene called with empty path.");
    return;
  }

  has_pending_stop_ = false;
  last_load_failed_ = false;

  auto& assetManager = registry_->Get<AssetManager>();
  SDL_Renderer* renderer = registry_->Get<EngineContext>().sdlRenderer;

  // Use the full path relative to the asset directory if it's a relative path.
  std::string fullPath = assetManager.GetFullPath(scenePath);

  Logger::Info("Loading scene: " + fullPath);

  // Acquire-before-release: stash the previous scene's tracked assets but defer releasing them
  // until the new scene's assets are resident, so any id shared by both scenes never
  // unloads/reloads across the swap. Entities are a different story - a scene script may spawn
  // entities as a side effect while it runs (the no-table path), so the old entities are cleared
  // up front, before the script executes, rather than after (which would wipe the new ones).
  std::vector<std::string> previousSceneAssets = std::move(current_scene_assets_);
  current_scene_assets_.clear();
  clearSceneEntities();

  auto releasePrevious = [&]() { assetManager.ReleaseAll(previousSceneAssets); };

  struct LoadingScope {
    bool& flag;
    explicit LoadingScope(bool& f) : flag(f) { flag = true; }
    ~LoadingScope() { flag = false; }
    LoadingScope(const LoadingScope&) = delete;
    LoadingScope& operator=(const LoadingScope&) = delete;
    LoadingScope(LoadingScope&&) = delete;
    LoadingScope& operator=(LoadingScope&&) = delete;
  } const loadingScope(loading_scene_);

  auto sceneBytes = ReadFileViaSDL(fullPath, &assetManager);
  bool decryptOk = false;
  sol::protected_function_result result;
  if (sceneBytes) {
    const bool requireProtected = (assetManager.GetAssetPak() != nullptr);
    decryptOk = DecryptLuaBytes(*sceneBytes, requireProtected);
    if (decryptOk) {
      result = lua_.safe_script(*sceneBytes, sol::script_pass_on_error, "@" + fullPath);
    }
    std::fill(sceneBytes->begin(), sceneBytes->end(), '\0');
    sceneBytes->clear();
  }
  if (!sceneBytes || !decryptOk || !result.valid()) {
    if (!sceneBytes) {
      Logger::ErrorLua("Failed to read scene '" + fullPath + "'");
    } else if (!decryptOk) {
      Logger::ErrorLua("Failed to decrypt or verify scene '" + fullPath + "'");
    } else {
      const sol::error err = result;
      Logger::ErrorLua("Failed to load scene '" + fullPath + "': " + std::string(err.what()));
    }
    releasePrevious();
    scene_running_ = false;
    current_scene_path_.clear();
    last_load_failed_ = true;
    return;
  }

  bool entryFuncFailed = false;
  if (result.return_count() > 0) {
    if (result[0].is<sol::table>()) {
      Logger::Info("Scene script returned a table. Attempting to load assets and entities...");
      sol::table sceneTable = result[0];

      // 1. Load Assets
      sol::optional<sol::table> assets = sceneTable["assets"];
      if (assets && assets->valid()) {
        auto& am = registry_->Get<AssetManager>();
        auto* mixer = registry_->Get<EngineContext>().mixer;
        int assetCount = 0;
        for (auto& [key, value] : *assets) {
          if (value.is<sol::table>()) {
            sol::table asset = value.as<sol::table>();
            std::string type = asset["type"];
            std::string id = asset["id"];
            std::string file = asset["file"];
            if (type == "texture") {
              am.AddTexture(renderer, id, file);
            } else if (type == "font") {
              float fontSize = asset["font_size"];
              am.AddFont(id, file, fontSize);
            } else if (type == "audio_clip") {
              if (mixer) am.AddAudioClip(mixer, id, file);
            }
            assetCount++;
          }
        }
        Logger::Info("Loaded " + std::to_string(assetCount) + " assets from scene table.");
      }

      // 1b. Derive the scene's required asset set from its data (sprite/font/audio ids +
      // tilemap + preload), validate every reference against the catalog, then acquire up
      // front before entities load.
      {
        auto& am = registry_->Get<AssetManager>();
        MIX_Mixer* mixer = registry_->Get<EngineContext>().mixer;
        const std::vector<AssetReference> refs = SceneAssetScanner::CollectRefs(sceneTable);

        if (const int failures = am.Validate(refs); failures > 0) {
          Logger::Error("Scene '" + fullPath + "' has " + std::to_string(failures) + " unresolved asset reference(s).");
          if (registry_->Get<GameConfig>().GetEngineOptions().assetValidationFatal) {
            Logger::ErrorLua("assetValidationFatal is set - aborting scene load for '" + fullPath + "'.");
            releasePrevious();
            scene_running_ = false;
            current_scene_path_.clear();
            last_load_failed_ = true;
            return;
          }
        }

        const int acquired = am.AcquireAll(refs, renderer, mixer);
        Logger::Info("Scene scan acquired " + std::to_string(acquired) + " required asset(s).");

        // New scene's assets are now resident. Track them, then release the previous
        // scene's set - ids shared by both stay loaded thanks to refcounting.
        std::vector<std::string> newSceneAssets;
        std::set<std::string> seen;
        for (const auto& ref : refs) {
          if (seen.insert(ref.id).second) newSceneAssets.push_back(ref.id);
        }
        TrackSceneAssets(newSceneAssets);
        releasePrevious();
      }

      // 2. Load Entities
      sol::optional<sol::table> entities = sceneTable["entities"];
      if (entities && entities->valid()) {
        int entityCount = 0;
        for (auto& [key, value] : *entities) {
          if (value.is<sol::table>()) {
            LuaEntityLoader::LoadEntityFromLua(registry_, value.as<sol::table>());
            entityCount++;
          }
        }
        Logger::Info("Loaded " + std::to_string(entityCount) + " entities from scene table.");
      }

      // 3. Try to call a 'run' or 'load' or 'setup' function if present
      sol::optional<sol::protected_function> runFunc = sceneTable["run"];
      if (!runFunc) runFunc = sceneTable["load"].get<sol::optional<sol::protected_function>>();
      if (!runFunc) runFunc = sceneTable["setup"].get<sol::optional<sol::protected_function>>();

      if (runFunc && runFunc->valid()) {
        Logger::Info("Found 'run/load/setup' function in scene table. Calling it...");
        auto funcResult = (*runFunc)(sceneTable);
        if (!funcResult.valid()) {
          sol::error err = funcResult;
          Logger::ErrorLua("Failed to run scene function: " + std::string(err.what()));
          entryFuncFailed = true;
        }
      }
    } else if (result[0].is<sol::protected_function>()) {
      // No scene table to scan up front. The returned function spawns the scene (and may
      // call acquire_scene_assets, which tracks its ids via TrackSceneAssets). Run it, then
      // release the previous scene's assets - shared ids it already re-acquired survive.
      Logger::Info("Scene script returned a function. Calling it...");
      sol::protected_function sceneFunc = result[0].as<sol::protected_function>();
      auto funcResult = sceneFunc();
      if (!funcResult.valid()) {
        sol::error err = funcResult;
        Logger::ErrorLua("Failed to run scene function: " + std::string(err.what()));
        entryFuncFailed = true;
      }
      releasePrevious();
    } else {
      releasePrevious();
    }
  } else {
    // No return value: the script built the scene as a side effect while it ran (entities +
    // any acquire_scene_assets call). Those are already in place; just release the old set.
    releasePrevious();
  }

  if (entryFuncFailed) {
    scene_running_ = false;
    current_scene_path_.clear();
    last_load_failed_ = true;
    return;
  }

  scene_running_ = true;
  current_scene_path_ = scenePath;
}

void SceneLoader::ReloadScene() {
  if (!current_scene_path_.empty()) {
    RequestLoadScene(current_scene_path_);
    return;
  }
  Logger::Warn("ReloadScene called but no scene is currently loaded.");
}

void SceneLoader::clearSceneEntities() {
  if (registry_ == nullptr) {
    return;
  }
  // Stop every playing track before the emitter entities vanish and reset AudioSystem
  // track-slot flags / stem groups so paused or stem-owned slots never leak across scenes.
  if (auto* audioSysPtr = registry_->TryGet<AudioSystem*>(); audioSysPtr != nullptr && *audioSysPtr != nullptr) {
    (*audioSysPtr)->OnSceneUnload();
  } else if (const auto* ctx = registry_->TryGet<EngineContext>(); ctx != nullptr && ctx->mixer != nullptr) {
    MIX_StopAllTracks(ctx->mixer, 0);
  }

  // Unmount all active OXML UI views before wiping user entities so controller:on_unmount runs and
  // view-acquired catalog assets release their refcounts cleanly (ENG-LUA-05).
  if (auto* uiRuntime = registry_->TryGet<UIRuntime>()) {
    uiRuntime->UnmountAllViews();
  }

  registry_->ClearUserEntities();
  if (auto* inputSystem = registry_->TryGet<InputSystem>()) {
    inputSystem->ResetLuaState();
  }
  if (auto* renderQueue = registry_->TryGet<RenderQueue>()) {
    renderQueue->Clear();
    renderQueue->ResetLayerYSort();
    renderQueue->ResetLayerMaterials();
  }
  if (auto* materialRegistry = registry_->TryGet<MaterialRegistry>()) {
    materialRegistry->ClearMaterials();
  }
  // Drop cached SDL_Texture* lookups for entities that were just cleared; the next sprite-emit
  // pass repopulates as entities are recreated.
  if (auto* spriteCache = registry_->TryGet<SpriteRenderCache>()) {
    spriteCache->Clear();
  }
  if (auto* particlePool = registry_->TryGet<ParticlePool>()) {
    particlePool->ClearAll();
  }
  if (auto* cameraShake = registry_->TryGet<CameraShakeState>()) {
    cameraShake->Reset();
  }
  RenderTextSystem::ClearRegistryCache(*registry_);
  // Same for cached MIX_Track* handles - emitters were cleared; AudioSystem
  // re-acquires and caches tracks for newly spawned emitters.
  if (auto* trackCache = registry_->TryGet<AudioTrackCache>()) {
    trackCache->Clear();
  }
  if (auto* tilemap = registry_->TryGet<TilemapSystem>()) {
    tilemap->Unload(*registry_);
    tilemap->ClearMaterials();
    tilemap->ClearPropSpawner();
    tilemap->ClearOnReload();
  }
  if (auto* debugReg = registry_->TryGet<octarine::debug::DebugMenuRegistry>()) {
    debugReg->ClearLuaOwned();
  }
}

void SceneLoader::TrackSceneAssets(const std::vector<std::string>& assetIds) {
  if (!loading_scene_ && !scene_running_) {
    // Assets acquired from the startup script before any scene is loaded are global
    // preloads and retain their baseline refcount across scene swaps.
    return;
  }
  for (const auto& id : assetIds) {
    if (std::ranges::find(current_scene_assets_, id) == current_scene_assets_.end()) {
      current_scene_assets_.push_back(id);
    }
  }
}

void SceneLoader::StopScene() {
  if (deferred_swaps_) {
    has_pending_scene_ = false;
    pending_scene_path_.clear();
    has_pending_stop_ = true;
    return;
  }
  stopSceneImmediate();
}

void SceneLoader::stopSceneImmediate() {
  Logger::Info("Stopping current scene (clearing entities).");
  clearSceneEntities();

  // Release the assets this scene acquired. (LoadScene sequences acquire-before-release itself
  // and does not route through here; this is the explicit-stop path.)
  if (!current_scene_assets_.empty()) {
    if (auto* assetManager = registry_->TryGet<AssetManager>()) {
      assetManager->ReleaseAll(current_scene_assets_);
    }
    current_scene_assets_.clear();
  }

  current_scene_path_.clear();
  scene_running_ = false;
}
