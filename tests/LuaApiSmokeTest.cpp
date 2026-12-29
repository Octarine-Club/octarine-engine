// Headless smoke test for the Lua binding surface.
//
// Constructs a real Game (its constructor is SDL-free — the real boot path also runs `Game game;`
// before SDL_Init) and replays Game::Setup's binding sequence without opening a window. Asserts
// that every registered component is reachable from Lua and that each free-function module and
// system surface actually installed. Catches the "wrote a module/binding but never wired it"
// class of bug at build/CI time instead of at runtime in the example project.
//
// Built only when OCTARINE_ENABLE_TESTS=ON. Exit code is the number of failed checks.

#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sol/sol.hpp>
#include <string>
#include <vector>

#include "Components/ScriptComponent.h"
#include "ECS/Registry.h"
#include "Engine/EngineBootstrap.h"
#include "Game/Game.h"
#include "Game/GameConfig.h"
#include "General/Logger.h"
#include "Lua/Bindings/InputSystemLuaBinding.h"
#include "Lua/Bindings/LuaComponentRegistry.h"
#include "Lua/Bindings/LuaSystemRegistry.h"
#include "Lua/Bindings/RegisterAllBindings.h"
#include "Lua/HotReload/ScriptHotReload.h"
#include "Lua/LuaApiManifest.h"
#include "Lua/Modules/LuaModuleRegistry.h"
#include "Lua/Modules/RegisterAllModules.h"
#include "Systems/InputSystem.h"
#include "Systems/ScriptSystem.h"
#include "TestBuildConfig.h"
#include "TestHarness.h"

namespace {
int& Failures() noexcept {
  static int failures = 0;
  return failures;
}

void Check(const bool condition, const std::string& what) {
  if (condition) {
    std::cout << "  ok   " << what << "\n";
  } else {
    std::cerr << "  FAIL " << what << "\n";
    ++Failures();
  }
}

bool IsFunction(sol::state& lua, const std::string& name) {
  const sol::object obj = lua[name];
  return obj.valid() && obj.get_type() == sol::type::function;
}

bool TableHasFunction(sol::state& lua, const std::string& table, const std::string& key) {
  const sol::object tableObj = lua[table];
  if (!tableObj.valid() || tableObj.get_type() != sol::type::table) return false;
  const sol::object fn = tableObj.as<sol::table>()[key];
  return fn.valid() && fn.get_type() == sol::type::function;
}
}  // namespace

OCTARINE_TEST_SUITE(LuaApiSmokeTest) {
  Failures() = 0;
  // Logger::Init brings up the dual main/lua spdlog sinks. ScriptHotReload calls
  // Logger::ErrorLua on failed reloads; without Init the lua sink shared_ptr is null and the
  // call AVs. Real binary calls this from Main; tests must do it explicitly.
  Logger::Init();

  Game game;  // SDL-free constructor - allocates Registry/EventBus/Renderer, opens no window.
  sol::state& lua = game.GetLua();
  engine_bootstrap::InstallLuaLibraries(lua);
  const auto preBinding = LuaApiManifest::SnapshotGlobals(lua);

  // Mirror Game::Setup's binding order: component types, then free-function modules, then
  // system surfaces, then common globals.
  engine_bootstrap::RegisterAllComponentBindings();

  ScriptSystem scriptSystem;
  scriptSystem.CreateLuaBindings(lua);  // primitives + component usertypes

  // Install modules one at a time, snapshotting globals around each call so LuaModuleRegistry
  // ends up with an exact "what globals did each module install" record - fed to modules.json.
  LuaModuleRegistry::clear();
  for (const auto& m : kLuaModules) {
    const auto before = LuaApiManifest::SnapshotGlobals(lua);
    m.install(lua, game);
    const auto after = LuaApiManifest::SnapshotGlobals(lua);
    std::vector<std::string> added;
    for (const auto& name : after) {
      if (before.find(name) == before.end()) added.push_back(name);
    }
    LuaModuleRegistry::registerModule(m.name, std::move(added));
  }

  InputSystem inputSystem;
  LuaSystemRegistry::clear();
  LuaSystemRegistry::registerSystem(inputSystem);
  LuaSystemRegistry::bindAll(lua);  // system surfaces (input.*)

  GameConfig defaultConfig{};
  engine_bootstrap::SetCommonLuaGlobals(lua, defaultConfig, /*startupMode=*/"", /*devMode=*/false);

  std::cout << "[components] usertypes + registry accessors\n";
  const auto& components = LuaComponentRegistry::all();
  Check(!components.empty(), "component registry is non-empty");
  for (const auto& entry : components) {
    const sol::object usertype = lua[entry.usertypeName];
    Check(usertype.valid(), "usertype '" + entry.usertypeName + "' bound");
    Check(TableHasFunction(lua, "registry", "has_" + entry.luaKey), "registry.has_" + entry.luaKey);
    Check(TableHasFunction(lua, "registry", "get_" + entry.luaKey), "registry.get_" + entry.luaKey);
  }

  std::cout << "[modules] each module installs at least one global\n";
  // If a module's install body becomes empty (or was removed), its captured global list is empty
  // and this fails. Catches "dropped from RegisterAllModules.cpp" without naming sentinels by hand.
  Check(!LuaModuleRegistry::all().empty(), "module registry is non-empty");
  for (const auto& m : LuaModuleRegistry::all()) {
    Check(!m.globals.empty(), m.name + "Module installed at least one global");
  }

  std::cout << "[primitives + systems]\n";
  Check(lua["vec2"].valid(), "vec2 usertype bound");
  Check(lua["entity"].valid(), "entity usertype bound");
  Check(lua["registry"].valid() && lua["registry"].get_type() == sol::type::table, "registry table present");
  Check(TableHasFunction(lua, "registry", "is_alive"), "registry.is_alive");
  Check(TableHasFunction(lua, "registry", "is_paused"), "registry.is_paused");
  Check(TableHasFunction(lua, "registry", "set_paused"), "registry.set_paused");
  Check(TableHasFunction(lua, "input", "is_key_down"), "input.is_key_down (InputSystem surface)");
  Check(lua["io"] == sol::lua_nil, "stock io library excluded (InstallLuaLibraries parity)");
  Check(IsFunction(lua, "dofile"), "sandboxed dofile override installed");
  Check(lua["game_window_width"].is<int>(), "game_window_width global installed");
  Check(lua["game_window_height"].is<int>(), "game_window_height global installed");
  Check(lua["oct_startup_mode"].is<std::string>(), "oct_startup_mode global installed");
  Check(lua["oct_dev_mode"].is<bool>(), "oct_dev_mode global installed");
  Check(IsFunction(lua, "set_sprite_material"), "set_sprite_material global installed");
  Check(IsFunction(lua, "get_sprite_material"), "get_sprite_material global installed");
  Check(IsFunction(lua, "set_primitive_material"), "set_primitive_material global installed");
  Check(IsFunction(lua, "get_primitive_material"), "get_primitive_material global installed");
  Check(IsFunction(lua, "set_text_material"), "set_text_material global installed");
  Check(IsFunction(lua, "get_text_material"), "get_text_material global installed");
  Check(TableHasFunction(lua, "materials", "set_world_post_process"), "materials.set_world_post_process");
  Check(TableHasFunction(lua, "materials", "set_bloom"), "materials.set_bloom");
  Check(TableHasFunction(lua, "materials", "set_bloom_enabled"), "materials.set_bloom_enabled");
  Check(TableHasFunction(lua, "tilemap", "set_ysort_material"), "tilemap.set_ysort_material");
  Check(TableHasFunction(lua, "tilemap", "set_layer_material"), "tilemap.set_layer_material");
  Check(IsFunction(lua, "set_debug_gui"), "set_debug_gui global installed");
  Check(IsFunction(lua, "toggle_debug_gui"), "toggle_debug_gui global installed");
  Check(IsFunction(lua, "is_debug_gui_visible"), "is_debug_gui_visible global installed");
  Check(!lua["is_debug_gui_visible"].call<bool>(), "is_debug_gui_visible returns false before GameConfig is set");
  if (game.GetRegistry()->TryGet<GameConfig>() == nullptr) {
    game.GetRegistry()->Set<GameConfig>(GameConfig{});
  }
  Check(!lua["is_debug_gui_visible"].call<bool>(), "is_debug_gui_visible starts false");
#ifdef OCTARINE_SHIPPED
  lua["set_debug_gui"].call(true);
  Check(!lua["is_debug_gui_visible"].call<bool>(), "is_debug_gui_visible stays false in shipped build");
#else
  lua["set_debug_gui"].call(true);
  Check(lua["is_debug_gui_visible"].call<bool>(), "is_debug_gui_visible reflects set_debug_gui(true)");
  lua["set_debug_gui"].call(false);
  Check(!lua["is_debug_gui_visible"].call<bool>(), "is_debug_gui_visible reflects set_debug_gui(false)");
#endif

  std::cout << "[file write surface] storage.*\n";
  for (const auto* fn : {"write", "read", "write_table", "read_table", "exists", "remove", "list", "write_save",
                         "read_save", "peek_save_meta", "list_saves", "remove_save", "copy_save"}) {
    Check(TableHasFunction(lua, "storage", fn), std::string("storage.") + fn);
  }

  std::cout << "[manifest] generator runs\n";
#ifdef LUA_API_SMOKE_OUTPUT
  const std::string smokeOutPath = LUA_API_SMOKE_OUTPUT;
#else
  const std::string smokeOutPath = "generated/lua_api.smoke.lua";
#endif
  Check(LuaApiManifest::Write(lua, preBinding, smokeOutPath), "manifest written");

#ifdef LUA_API_COMPONENTS_OUTPUT
  Check(LuaApiManifest::WriteComponentsJson(LUA_API_COMPONENTS_OUTPUT), "components.json written");
#endif
#ifdef LUA_API_MODULES_OUTPUT
  Check(LuaApiManifest::WriteModulesJson(LUA_API_MODULES_OUTPUT), "modules.json written");
#endif

#ifndef OCTARINE_SHIPPED
  std::cout << "[hot-reload] ScriptHotReload swap + state preservation + error containment\n";
  {
    auto* reg = game.GetRegistry();
    reg->Set<ScriptHotReload>(ScriptHotReload());
    auto& hotReload = reg->Get<ScriptHotReload>();

    const auto tempDir = std::filesystem::temp_directory_path() / "octarine-hotreload-test";
    std::error_code ec;
    std::filesystem::create_directories(tempDir, ec);
    const auto scriptPath = (tempDir / "fixture.lua").string();

    const auto WriteScript = [&](const std::string& body) {
      std::ofstream f(scriptPath, std::ios::trunc);
      f << body;
      f.close();
    };

    // v1: on_update writes 'kind = "v1"' into self.data.
    WriteScript(
        "return {\n"
        "  data = { kind = 'initial', persisted = 42 },\n"
        "  on_update = function(self, e, dt) self.data.kind = 'v1' end,\n"
        "}\n");

    // Load v1 manually via dofile (mirrors what FromSource does in the binding).
    sol::protected_function_result loadV1 = lua["dofile"](scriptPath);
    Check(loadV1.valid(), "fixture v1 loads");
    sol::table v1Table = loadV1;
    const sol::protected_function v1Update = v1Table["on_update"];

    // Author-side mutation before reload: bump a value that must survive the swap.
    v1Table["data"]["persisted"] = 99;

    ScriptComponent sc(v1Table, v1Update, sol::protected_function(sol::lua_nil), sol::protected_function(sol::lua_nil),
                       sol::protected_function(sol::lua_nil), scriptPath);
    const Entity ent = reg->CreateEntity();
    reg->AddComponent(ent, std::move(sc));

    // Drive v1 once so 'kind' is set to "v1".
    {
      auto& live = reg->GetComponent<ScriptComponent>(ent);
      live.updateFunction(live.script_table, ent, 0.016F);
      sol::optional<std::string> kindOpt = live.script_table["data"]["kind"];
      Check(kindOpt.value_or("<missing>") == "v1", "v1 on_update fires (kind == 'v1')");
    }

    // v2: same file, different behavior. Save *should* be picked up by ForceReloadAll.
    WriteScript(
        "return {\n"
        "  data = { kind = 'shadow', persisted = 0 },\n"
        "  on_update = function(self, e, dt) self.data.kind = 'v2' end,\n"
        "}\n");
    hotReload.ForceReloadAll(*reg, lua);
    {
      auto& live = reg->GetComponent<ScriptComponent>(ent);
      live.updateFunction(live.script_table, ent, 0.016F);
      sol::optional<sol::table> dataOpt = live.script_table["data"];
      sol::optional<std::string> kindOpt = dataOpt ? dataOpt->get<sol::optional<std::string>>("kind") : sol::nullopt;
      Check(kindOpt.value_or("<missing>") == "v2", "v2 on_update fires after reload (kind == 'v2')");
      sol::optional<int> persistedOpt = dataOpt ? dataOpt->get<sol::optional<int>>("persisted") : sol::nullopt;
      Check(persistedOpt.value_or(-1) == 99, "script_table.data preserved across reload (persisted == 99)");
      Check(hotReload.LastReload().error.empty(), "successful reload leaves no last-error");
    }

    // Syntax error: reload must log + leave prior callbacks intact.
    WriteScript("return { on_update = function(self, e, dt) self.data.kind = 'v3' end,\n");  // missing closing }
    hotReload.ForceReloadAll(*reg, lua);
    {
      auto& live = reg->GetComponent<ScriptComponent>(ent);
      live.updateFunction(live.script_table, ent, 0.016F);
      sol::optional<std::string> kindOpt = live.script_table["data"]["kind"];
      Check(kindOpt.value_or("<missing>") == "v2", "syntax-error reload preserves prior callback (kind still 'v2')");
      Check(!hotReload.LastReload().error.empty(), "failed reload records error");
    }

    std::filesystem::remove_all(tempDir, ec);
  }
#endif

  const int failures = Failures();
  if (failures == 0) {
    std::cout << "\nLua API smoke test: PASS\n";
  } else {
    std::cerr << "\nLua API smoke test: " << failures << " FAILED\n";
  }
  return failures;
}
