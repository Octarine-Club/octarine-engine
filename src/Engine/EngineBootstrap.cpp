#include "Engine/EngineBootstrap.h"

#include <SDL3/SDL.h>

#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>

#include "AssetManager/AssetManager.h"
#include "AssetManager/SdlFileReader.h"
#include "Audio/AudioGainRegistry.h"
#include "Audio/AudioTrackCache.h"
#include "Components/CameraComponents.h"
#include "Components/ViewportInfo.h"
#include "Crypto/LuaProtect.h"
#include "Debug/DebugMenuRegistry.h"
#include "ECS/EntityPool.h"
#include "ECS/Registry.h"
#include "Engine/GameModuleHooks.h"
#include "EventBus/EventBus.h"
#include "Game/EngineContext.h"
#include "Game/Game.h"
#include "Game/GameConfig.h"
#include "General/Logger.h"
#include "General/LuaGcConfig.h"
#include "General/Rect.h"
#include "Lua/Bindings/RegisterAllBindings.h"
#include "Lua/HotReload/ScriptHotReload.h"
#include "Lua/LuaTraceback.h"
#include "Lua/Modules/RegisterAllModules.h"
#include "Renderer/MaterialRegistry.h"
#include "Renderer/RenderQueue.h"
#include "Renderer/SpriteRenderCache.h"
#include "Systems/InputSystem.h"
#include "Systems/TilemapSystem.h"

namespace {
std::string ResolveDofilePath(const std::string& rawPath, const AssetManager* assets) {
  if (rawPath.empty()) return {};
  if (assets != nullptr && (!assets->GetBasePath().empty() || assets->GetAssetPak() != nullptr)) {
    return assets->GetFullPath(rawPath);
  }
  const std::filesystem::path p(rawPath);
  if (p.is_absolute()) return rawPath;
  const std::filesystem::path norm = p.lexically_normal();
  if (norm.empty() || *norm.begin() == "..") return {};
  return norm.string();
}

int PushDofileError(lua_State* L, const std::string& msg) {
  luaL_where(L, 1);
  lua_pushlstring(L, msg.data(), msg.size());
  lua_concat(L, 2);
  return -1;
}

int TryDofileViaSDL(lua_State* L, const char* rawPathCStr, const std::size_t rawPathLen) {
  const std::string rawPath(rawPathCStr, rawPathLen);

  lua_getfield(L, LUA_REGISTRYINDEX, "octarine_assets");
  const auto* assets = static_cast<const AssetManager*>(lua_touserdata(L, -1));
  lua_pop(L, 1);

  const std::string path = ResolveDofilePath(rawPath, assets);
  if (path.empty()) {
    return PushDofileError(L, "dofile: rejected path '" + rawPath + "'");
  }

  auto bytes = ReadFileViaSDL(path, assets);
  if (!bytes) {
    return PushDofileError(L, "dofile: cannot open '" + path + "'");
  }
  const bool wasScrambledOct = bytes->size() >= 4 && std::memcmp(bytes->data(), "\x1bOCT", 4) == 0;
  const bool requireProtected = (assets != nullptr && assets->GetAssetPak() != nullptr);
  if (!DecryptLuaBytes(*bytes, requireProtected)) {
    return PushDofileError(L, "dofile: rejected unprotected or corrupted script '" + path + "'");
  }

  lua_settop(L, 0);
  lua_pushcfunction(L, &octarine::lua_util::LuaTracebackHandler);
  const int msghIdx = lua_gettop(L);
  const std::string chunkname = "@" + path;
  const char* loadMode = wasScrambledOct ? "b" : "t";
  const int loadRc = luaL_loadbufferx(L, bytes->data(), bytes->size(), chunkname.c_str(), loadMode);
  std::fill(bytes->begin(), bytes->end(), '\0');
  bytes->clear();
  if (loadRc != 0) {
    const char* err = lua_tostring(L, -1);
    return PushDofileError(L, "dofile load '" + path + "': " + (err != nullptr ? err : ""));
  }
  if (lua_pcall(L, 0, LUA_MULTRET, msghIdx) != 0) {
    const char* err = lua_tostring(L, -1);
    return PushDofileError(L, "dofile run '" + path + "': " + (err != nullptr ? err : ""));
  }
  lua_remove(L, msghIdx);
  return lua_gettop(L);
}

int LuaDofileViaSDL(lua_State* L) {
  // Keep only trivial POD locals in this frame: C Lua longjmp in luaL_checklstring/lua_error
  // would otherwise bypass C++ destructors and leak heap-backed strings.
  std::size_t plen = 0;
  const char* p = luaL_checklstring(L, 1, &plen);
  const int rc = TryDofileViaSDL(L, p, plen);
  if (rc < 0) {
    return lua_error(L);
  }
  return rc;
}

#ifndef OCTARINE_SHIPPED
std::unordered_map<std::string, sol::object> SnapshotGlobalValues(sol::state& lua) {
  std::unordered_map<std::string, sol::object> out;
  for (const auto& [k, v] : lua.globals()) {
    if (k.get_type() == sol::type::string) {
      out.emplace(k.as<std::string>(), v);
    }
  }
  return out;
}

void CheckGameModuleGlobalOverwrites(sol::state& lua,
                                     const std::unordered_map<std::string, sol::object>& engineGlobals) {
  for (const auto& [name, beforeVal] : engineGlobals) {
    const sol::object afterVal = lua.globals().raw_get<sol::object>(name);
    if (afterVal != beforeVal) {
      Logger::Error("game_module::InstallLuaFunctions overwrote engine-owned Lua global '" + name +
                    "'. Remove the duplicate game-module binding.");
    }
  }
}
#endif
}  // namespace

namespace engine_bootstrap {
void InstallLuaLibraries(sol::state& lua) {
  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);

  // Override Lua's stock `dofile` so chunks load through SDL_IO too. Must run after
  // open_libraries (which installs the default dofile we're replacing).
  lua_State* L = lua.lua_state();
  lua_pushcfunction(L, &LuaDofileViaSDL);
  lua_setglobal(L, "dofile");

  // Install shipped-safe C traceback handler for all sol::protected_function calls.
  // Installed before LuaApiManifest::SnapshotGlobals so sol2's internal handler global
  // stays out of generated API manifests.
  lua_pushcfunction(L, &octarine::lua_util::LuaTracebackHandler);
  sol::stack_reference handlerRef(L, -1);
  sol::protected_function::set_default_handler(handlerRef);
  lua_pop(L, 1);

#ifdef OCTARINE_SHIPPED
  // In shipped builds, disable string.dump and stock load/loadfile to prevent runtime script dumping
  // or arbitrary file loading by injected scripts.
  lua.script("if string then string.dump = nil end; load = nil; loadfile = nil;");
#endif
}

void InstallCoreSingletons(Registry& registry, EngineContext& context, const int windowWidth, const int windowHeight,
                           const bool withFramePathCaches, sol::state* lua) {
  const octarine::Rect camera{0, 0, static_cast<float>(windowWidth), static_cast<float>(windowHeight)};

  const size_t rqCapacity = (context.config != nullptr) ? context.config->GetEngineOptions().renderQueueCapacity
                                                        : Constants::kInitialRenderQueueCapacity;
  registry.Set<RenderQueue>(RenderQueue(rqCapacity));
  registry.Set<CameraComponent>(CameraComponent{camera});
  registry.Set<TilemapSystem>(TilemapSystem());
  auto& assetManager = registry.Set<AssetManager>(AssetManager());
  auto& materialRegistry = registry.Set<MaterialRegistry>(MaterialRegistry(context.sdlRenderer, &assetManager));
  registry.Set<ViewportInfo>(ViewportInfo{0, 0, static_cast<float>(windowWidth), static_cast<float>(windowHeight)});
  if (withFramePathCaches) {
    // Entity-keyed backend-handle caches (SpriteRenderCache for SDL_Texture*,
    // AudioTrackCache for MIX_Track*). Skipped during asset baking.
    registry.Set<SpriteRenderCache>(SpriteRenderCache());
    registry.Set<AudioTrackCache>(AudioTrackCache());
  }

  // Publish the now-live AssetManager and MaterialRegistry onto the context so consumers reach
  // them without a separate Registry::Get round-trip. Caller is responsible for the other
  // context fields (sdlRenderer/sdlWindow/eventBus/mixer/config).
  context.assets = &assetManager;
  context.materials = &materialRegistry;

  // Store AssetManager in the Lua registry so C-functions (like LuaDofileViaSDL) can access it
  // and resolve scripts transparently from asset_bundle.pak.
  registry.Set<octarine::debug::DebugMenuRegistry>(octarine::debug::DebugMenuRegistry());
  if (lua != nullptr) {
    registry.Set<sol::state*>(lua);
    lua_State* L = lua->lua_state();
    lua_pushlightuserdata(L, &assetManager);
    lua_setfield(L, LUA_REGISTRYINDEX, "octarine_assets");
    octarine::ConfigureLuaGcFromEnv(L);
  }
}

void InstallPoolAndSingletons(Registry& registry) {
  registry.Set<EntityPoolManager>(EntityPoolManager());
  registry.Set<octarine::LuaScriptHotReloadTracker>(octarine::LuaScriptHotReloadTracker{});
  auto& audioGainRegistry = registry.Set<octarine::AudioGainRegistry>(octarine::AudioGainRegistry{});
  if (auto* engCtx = registry.TryGet<EngineContext>(); engCtx != nullptr && engCtx->eventBus != nullptr) {
    audioGainRegistry.Subscribe(*engCtx->eventBus);
  }
  game_module::InstallSingletons(registry);
}

InputSystem& InstallInputSystem(Registry& registry, const std::unique_ptr<EventBus>& eventBus) {
  // InputSystem owned by the Registry so Lua bindings + event subscriptions outlive any
  // single scene script reload. Must be Set before ScriptSystem::CreateLuaBindings so the
  // `input` table is installed alongside ScriptSystem's globals.
  auto& inputSystem = registry.Set<InputSystem>(InputSystem());
  inputSystem.SubscribeToEvents(eventBus, &registry);
  return inputSystem;
}

void RegisterAllComponentBindings() {
  // Component bindings (LuaBinding<T> specializations) must be registered BEFORE
  // ScriptSystem's CreateLuaBindings runs — usertypes + registry.has_/get_ are populated
  // from LuaComponentRegistry at that point.
  RegisterAllLuaBindings();
  game_module::RegisterComponentBindings();
}

void InstallLuaModules(sol::state& lua, Game& game) {
  RegisterAllLuaModules(lua, game);
#ifndef OCTARINE_SHIPPED
  const auto engineGlobals = SnapshotGlobalValues(lua);
#endif
  game_module::InstallLuaFunctions(lua, game);
#ifndef OCTARINE_SHIPPED
  CheckGameModuleGlobalOverwrites(lua, engineGlobals);
#endif
}

void SetCommonLuaGlobals(sol::state& lua, const GameConfig& config, const std::string& startupMode, bool devMode) {
  lua["game_window_width"] = config.windowWidth;
  lua["game_window_height"] = config.windowHeight;
  lua["oct_startup_mode"] = startupMode;
#ifdef OCTARINE_SHIPPED
  (void)devMode;
  lua["oct_dev_mode"] = false;
#else
  lua["oct_dev_mode"] = devMode;
#endif
}
}  // namespace engine_bootstrap
