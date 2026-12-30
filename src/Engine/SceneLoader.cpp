#include "Engine/SceneLoader.h"

#include <SDL3_mixer/SDL_mixer.h>

#include <algorithm>
#include <chrono>
#include <iomanip>
#include <lua.hpp>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "AssetManager/AssetManager.h"
#include "AssetManager/SceneAssetScanner.h"
#include "AssetManager/SdlFileReader.h"
#include "Audio/AudioTrackCache.h"
#include "Components/CameraComponents.h"
#include "Components/ScriptComponent.h"
#include "Crypto/LuaProtect.h"
#include "Debug/DebugMenuRegistry.h"
#include "ECS/Registry.h"
#include "Engine/GameModuleHooks.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "General/Logger.h"
#include "Lua/HotReload/ParticleEffectHotReload.h"
#include "Lua/HotReload/ScriptHotReload.h"
#include "Lua/LuaEntityLoader.h"
#include "Renderer/MaterialRegistry.h"
#include "Renderer/RenderQueue.h"
#include "Renderer/SpriteRenderCache.h"
#include "Systems/AudioSystem.h"
#include "Systems/CameraFollowSystem.h"
#include "Systems/InputSystem.h"
#include "Systems/ParticleSimulationSystem.h"
#include "Systems/Particles/ParticleWorld.h"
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

namespace {
using SteadyClock = std::chrono::steady_clock;

double ElapsedMs(const SteadyClock::time_point start) {
  return std::chrono::duration<double, std::milli>(SteadyClock::now() - start).count();
}

void LogSceneLoadProfile(const SceneLoadProfile& profile) {
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(2) << "SceneLoader::LoadScene profile [" << profile.scenePath
      << "]: totalMs=" << profile.totalMs << ", manifestMs=" << profile.manifestMs << ", scriptMs=" << profile.scriptMs
      << ", textureMs=" << profile.textureMs << ", audioMs=" << profile.audioMs << ", tilemapMs=" << profile.tilemapMs
      << ", entityCount=" << profile.entityCount;
  Logger::Info(oss.str());
}

void AddTimedPhase(const AssetType type, const double elapsedMs, SceneLoadProfile& profile) {
  switch (type) {
    case AssetType::Texture:
      profile.textureMs += elapsedMs;
      break;
    case AssetType::Audio:
      profile.audioMs += elapsedMs;
      break;
    case AssetType::Tilemap:
      profile.tilemapMs += elapsedMs;
      break;
    case AssetType::Font:
    case AssetType::UIView:
    case AssetType::UIStyle:
    case AssetType::Shader:
      break;
  }
}
}  // namespace

void SceneLoader::loadSceneTableAssets(const sol::table& sceneTable, SDL_Renderer* renderer,
                                       SceneLoadProfile& profile) {
  sol::optional<sol::table> assets = sceneTable["assets"];
  if (!assets || !assets->valid()) {
    return;
  }
  auto& am = registry_->Get<AssetManager>();
  auto* mixer = registry_->Get<EngineContext>().mixer;
  int assetCount = 0;
  for (auto& [key, value] : *assets) {
    if (!value.is<sol::table>()) {
      continue;
    }
    sol::table asset = value.as<sol::table>();
    const std::string type = asset["type"];
    const std::string id = asset["id"];
    const std::string file = asset["file"];
    const auto t0 = SteadyClock::now();
    if (type == "texture") {
      am.AddTexture(renderer, id, file);
      profile.textureMs += ElapsedMs(t0);
    } else if (type == "font") {
      const float fontSize = asset["font_size"];
      am.AddFont(id, file, fontSize);
    } else if (type == "audio_clip") {
      if (mixer) am.AddAudioClip(mixer, id, file);
      profile.audioMs += ElapsedMs(t0);
    }
    assetCount++;
  }
  Logger::Info("Loaded " + std::to_string(assetCount) + " assets from scene table.");
}

bool SceneLoader::acquireSceneTableRefs(const sol::table& sceneTable, const std::string& fullPath,
                                        SDL_Renderer* renderer, SceneLoadProfile& profile) {
  auto& am = registry_->Get<AssetManager>();
  MIX_Mixer* mixer = registry_->Get<EngineContext>().mixer;

  const auto manifestStart = SteadyClock::now();
  const std::vector<AssetReference> refs = SceneAssetScanner::CollectRefs(sceneTable);
  const int failures = am.Validate(refs);
  profile.manifestMs += ElapsedMs(manifestStart);

  if (failures > 0) {
    Logger::Error("Scene '" + fullPath + "' has " + std::to_string(failures) + " unresolved asset reference(s).");
    if (registry_->Get<GameConfig>().GetEngineOptions().assetValidationFatal) {
      Logger::ErrorLua("assetValidationFatal is set - aborting scene load for '" + fullPath + "'.");
      return false;
    }
  }

  std::set<std::string> seen;
  std::vector<std::string> newSceneAssets;
  int acquired = 0;
  for (const auto& ref : refs) {
    if (!seen.insert(ref.id).second) {
      continue;
    }
    newSceneAssets.push_back(ref.id);
    const CatalogEntry* entry = am.GetCatalog().Find(ref.id);
    const auto t0 = SteadyClock::now();
    if (am.Acquire(ref.id, renderer, mixer)) {
      ++acquired;
    }
    if (entry != nullptr) {
      AddTimedPhase(entry->type, ElapsedMs(t0), profile);
    }
  }
  Logger::Info("Scene scan acquired " + std::to_string(acquired) + " required asset(s).");
  TrackSceneAssets(newSceneAssets);
  return true;
}

bool SceneLoader::executeSceneTable(const sol::table& sceneTable, const std::string& fullPath, SDL_Renderer* renderer,
                                    SceneLoadProfile& profile, const std::vector<std::string>& previousSceneAssets) {
  Logger::Info("Scene script returned a table. Attempting to load assets and entities...");
  auto& assetManager = registry_->Get<AssetManager>();

  loadSceneTableAssets(sceneTable, renderer, profile);
  if (!acquireSceneTableRefs(sceneTable, fullPath, renderer, profile)) {
    assetManager.ReleaseAll(previousSceneAssets);
    return false;
  }
  assetManager.ReleaseAll(previousSceneAssets);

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

  sol::optional<sol::protected_function> runFunc = sceneTable["run"];
  if (!runFunc) runFunc = sceneTable["load"].get<sol::optional<sol::protected_function>>();
  if (!runFunc) runFunc = sceneTable["setup"].get<sol::optional<sol::protected_function>>();

  if (runFunc && runFunc->valid()) {
    Logger::Info("Found 'run/load/setup' function in scene table. Calling it...");
    const auto runStart = SteadyClock::now();
    auto funcResult = (*runFunc)(sceneTable);
    profile.scriptMs += ElapsedMs(runStart);
    if (!funcResult.valid()) {
      const sol::error err = funcResult;
      Logger::ErrorLua("Failed to run scene function: " + std::string(err.what()));
      return false;
    }
  }
  return true;
}

namespace {
void LogSceneScriptFailure(const std::string& fullPath, const bool hasBytes, const bool decryptOk,
                           const sol::protected_function_result& result) {
  if (!hasBytes) {
    Logger::ErrorLua("Failed to read scene '" + fullPath + "'");
  } else if (!decryptOk) {
    Logger::ErrorLua("Failed to decrypt or verify scene '" + fullPath + "'");
  } else {
    const sol::error err = result;
    Logger::ErrorLua("Failed to load scene '" + fullPath + "': " + std::string(err.what()));
  }
}

bool ExecuteSceneFunctionReturn(const sol::protected_function& fn, SceneLoadProfile& profile) {
  Logger::Info("Scene script returned a function. Calling it...");
  const auto fnStart = SteadyClock::now();
  auto funcResult = fn();
  profile.scriptMs += ElapsedMs(fnStart);
  if (!funcResult.valid()) {
    const sol::error err = funcResult;
    Logger::ErrorLua("Failed to run scene function: " + std::string(err.what()));
    return false;
  }
  return true;
}
}  // namespace

void SceneLoader::LoadScene(const std::string& scenePath) {
  if (scenePath.empty()) {
    Logger::Warn("LoadScene called with empty path.");
    return;
  }

  const auto loadStart = SteadyClock::now();
  SceneLoadProfile profile{};
  profile.scenePath = scenePath;

  has_pending_stop_ = false;
  last_load_failed_ = false;

  auto& assetManager = registry_->Get<AssetManager>();
  SDL_Renderer* renderer = registry_->Get<EngineContext>().sdlRenderer;
  const std::string fullPath = assetManager.GetFullPath(scenePath);
  Logger::Info("Loading scene: " + fullPath);

  std::vector<std::string> previousSceneAssets = std::move(current_scene_assets_);
  current_scene_assets_.clear();
  clearSceneEntities();

  struct LoadingScope {
    bool& flag;
    explicit LoadingScope(bool& f) : flag(f) { flag = true; }
    ~LoadingScope() { flag = false; }
    LoadingScope(const LoadingScope&) = delete;
    LoadingScope& operator=(const LoadingScope&) = delete;
    LoadingScope(LoadingScope&&) = delete;
    LoadingScope& operator=(LoadingScope&&) = delete;
  } const loadingScope(loading_scene_);

  const auto scriptStart = SteadyClock::now();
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
  profile.scriptMs += ElapsedMs(scriptStart);

  if (!sceneBytes || !decryptOk || !result.valid()) {
    LogSceneScriptFailure(fullPath, sceneBytes.has_value(), decryptOk, result);
    assetManager.ReleaseAll(previousSceneAssets);
    scene_running_ = false;
    current_scene_path_.clear();
    last_load_failed_ = true;
    return;
  }

  bool ok = true;
  if (result.return_count() > 0 && result[0].is<sol::table>()) {
    ok = executeSceneTable(result[0].as<sol::table>(), fullPath, renderer, profile, previousSceneAssets);
  } else if (result.return_count() > 0 && result[0].is<sol::protected_function>()) {
    ok = ExecuteSceneFunctionReturn(result[0].as<sol::protected_function>(), profile);
    assetManager.ReleaseAll(previousSceneAssets);
  } else {
    assetManager.ReleaseAll(previousSceneAssets);
  }

  if (!ok) {
    scene_running_ = false;
    current_scene_path_.clear();
    last_load_failed_ = true;
    return;
  }

  scene_running_ = true;
  current_scene_path_ = scenePath;
  profile.entityCount = registry_->GetUserEntityCount();
  profile.totalMs = ElapsedMs(loadStart);
  last_load_profile_ = profile;
  LogSceneLoadProfile(profile);
}

void SceneLoader::ReloadScene() {
  if (!current_scene_path_.empty()) {
    RequestLoadScene(current_scene_path_);
    return;
  }
  Logger::Warn("ReloadScene called but no scene is currently loaded.");
}

namespace {

void ClearSceneRenderAndWorldCaches(Registry& registry) {
  if (auto* renderQueue = registry.TryGet<RenderQueue>()) {
    renderQueue->Clear();
    renderQueue->ResetLayerYSort();
    renderQueue->ResetLayerMaterials();
  }
  if (auto* materialRegistry = registry.TryGet<MaterialRegistry>()) {
    materialRegistry->ClearMaterials();
  }
  // Drop cached SDL_Texture* lookups for entities that were just cleared; the next sprite-emit
  // pass repopulates as entities are recreated.
  if (auto* spriteCache = registry.TryGet<SpriteRenderCache>()) {
    spriteCache->Clear();
  }
  if (auto* particleWorld = registry.TryGet<octarine::particles::ParticleWorld>()) {
    particleWorld->ClearActive();
    particleWorld->ClearAttractors();
    particleWorld->Effects().ClearSceneScoped();
  }
#ifndef OCTARINE_SHIPPED
  if (auto* particleHotReload = registry.TryGet<octarine::particles::ParticleEffectHotReload>()) {
    particleHotReload->UnwatchSceneScoped();
  }
#endif
  if (auto* cameraShake = registry.TryGet<CameraShakeState>()) {
    cameraShake->Reset();
  }
  if (auto* camera = registry.TryGet<CameraComponent>()) {
    camera->viewport.x = 0.0F;
    camera->viewport.y = 0.0F;
    camera->zoom = 1.0F;
    if (const auto* config = registry.TryGet<GameConfig>()) {
      if (config->windowWidth > 0 && config->windowHeight > 0) {
        camera->viewport.w = static_cast<float>(config->windowWidth);
        camera->viewport.h = static_cast<float>(config->windowHeight);
      }
    }
  }
  RenderTextSystem::ClearRegistryCache(registry);
}

struct PendingScriptDestroy {
  Entity entity{};
  sol::table scriptTable{sol::lua_nil};
  sol::protected_function fn{sol::lua_nil};
};

void InvokeSceneScriptOnDestroy(Registry& registry) {
  auto query = registry.CreateQuery<ScriptComponent>();
  std::vector<PendingScriptDestroy> pending;
  query->ForEach([&](const Entity entity, const ScriptComponent& script) {
    if (script.onDestroyFunction.valid()) {
      pending.push_back(PendingScriptDestroy{entity, script.script_table, script.onDestroyFunction});
    }
  });
  for (auto& item : pending) {
    if (!registry.IsAlive(item.entity)) {
      continue;
    }
    if (auto res = item.fn(item.scriptTable, item.entity); !res.valid()) {
      const sol::error err = res;
      Logger::ErrorLua("ScriptComponent on_destroy error: " + std::string(err.what()));
    }
  }
}

void ClearSceneAudioTilemapAndDebugState(Registry& registry) {
  // Same for cached MIX_Track* handles - emitters were cleared; AudioSystem
  // re-acquires and caches tracks for newly spawned emitters.
  if (auto* trackCache = registry.TryGet<AudioTrackCache>()) {
    trackCache->Clear();
  }
  if (auto* tilemap = registry.TryGet<TilemapSystem>()) {
    tilemap->Unload(registry);
    tilemap->ClearMaterials();
    tilemap->ClearPropSpawner();
    tilemap->ClearOnReload();
  }
  if (auto* debugReg = registry.TryGet<octarine::debug::DebugMenuRegistry>()) {
    debugReg->ClearLuaOwned();
  }
}

}  // namespace

void SceneLoader::clearSceneEntities() {
  if (registry_ == nullptr) {
    return;
  }
  // Run script on_destroy callbacks first while entities and native singletons remain valid
  // (during Game::Destroy(), UI views are already torn down beforehand).
  InvokeSceneScriptOnDestroy(*registry_);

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
  ClearSceneRenderAndWorldCaches(*registry_);
  ClearSceneAudioTilemapAndDebugState(*registry_);
  game_module::InvokeOnSceneUnload(*registry_);

  if (lua_State* const luaState = lua_.lua_state(); luaState != nullptr) {
    // Sweep dead scene closures, tables, and userdata refs now so GC debt does not carry
    // into the next scene's frames.
    lua_gc(luaState, LUA_GCCOLLECT, 0);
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
  if (registry_ != nullptr && !current_scene_assets_.empty()) {
    if (auto* assetManager = registry_->TryGet<AssetManager>()) {
      assetManager->ReleaseAll(current_scene_assets_);
    }
    current_scene_assets_.clear();
  }

  current_scene_path_.clear();
  scene_running_ = false;
}
