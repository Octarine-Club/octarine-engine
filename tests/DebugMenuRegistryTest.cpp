#include <iostream>
#include <sol/sol.hpp>
#include <string>

#include "Debug/DebugMenuRegistry.h"
#include "Debug/DebugShortcut.h"
#include "Debug/Panels/DebugLuaConsolePanel.h"
#include "Debug/SystemProfilerTracker.h"
#include "ECS/Entity.h"
#include "ECS/Registry.h"
#include "Game/Game.h"
#include "General/Logger.h"
#include "Lua/Modules/DevModuleLuaBinding.h"
#include "Lua/Modules/RegisterAllModules.h"
#include "TestHarness.h"

using octarine::test::Check;

OCTARINE_TEST_SUITE(DebugMenuRegistryTest) {
  using namespace octarine::debug;

  std::cout << "[DebugMenuRegistry] Basic Registration & Defaults\n";
  {
    DebugMenuRegistry reg;
    bool panelDrawn = false;
    reg.RegisterPanel({
        .id = "test.panel",
        .category = "Game",
        .title = "Test Panel",
        .shortcut = "F3",
        .drawCallback = [&](Registry&) { panelDrawn = true; },
    });

    const auto* p = reg.FindPanel("test.panel");
    Check(p != nullptr, "registered panel is findable");
    Check(!reg.IsPanelOpen("test.panel"), "panel defaults to closed (isOpen == false)");

    reg.SetPanelOpen("test.panel", true);
    Check(reg.IsPanelOpen("test.panel"), "SetPanelOpen(true) sets isOpen to true");

    reg.CloseAllPanels();
    Check(!reg.IsPanelOpen("test.panel"), "CloseAllPanels closes open panels");

    bool actionFired = false;
    reg.RegisterAction("Game/Cheats/Test Action", [&](Registry&) { actionFired = true; }, "Ctrl+T");
    Check(reg.Actions().size() == 1, "action registered");
    Check(reg.Actions()[0].category == "Game", "action category parsed");
    Check(reg.Actions()[0].label == "Cheats/Test Action", "action label parsed");

    bool toggleState = false;
    reg.RegisterToggle("Game/GodMode", [&]() { return toggleState; }, [&](bool v) { toggleState = v; });
    Check(reg.Toggles().size() == 1, "toggle registered");
    Check(!reg.Toggles()[0].getter(), "toggle getter works");
    reg.Toggles()[0].setter(true);
    Check(toggleState, "toggle setter works");

    int watchValue = 42;
    reg.RegisterWatch("Test Watch", [&]() { return std::to_string(watchValue); });
    Check(reg.Watches().size() == 1, "watch registered");
    Check(reg.Watches()[0].valueFormatter() == "42", "watch formatter returns value");
    reg.UnregisterWatch("Test Watch");
    Check(reg.Watches().empty(), "UnregisterWatch removes watch");
  }

  std::cout << "[DebugMenuRegistry] In-Place Hot Reload & Open State Preservation\n";
  {
    DebugMenuRegistry reg;
    int drawCountV1 = 0;
    reg.RegisterPanel({
        .id = "hot.reload.panel",
        .category = "Game",
        .title = "V1",
        .drawCallback = [&](Registry&) { ++drawCountV1; },
    });
    reg.SetPanelOpen("hot.reload.panel", true);

    int drawCountV2 = 0;
    reg.RegisterPanel({
        .id = "hot.reload.panel",
        .category = "Game",
        .title = "V2",
        .drawCallback = [&](Registry&) { ++drawCountV2; },
    });

    const auto* p = reg.FindPanel("hot.reload.panel");
    Check(p != nullptr && p->title == "V2", "title updated to V2");
    Check(reg.IsPanelOpen("hot.reload.panel"), "panel remains open across re-registration");
    Check(reg.Panels().size() == 1, "panel vector does not duplicate entries");

    reg.RegisterAction("Game/Action", [](Registry&) {}, "A1");
    reg.RegisterAction("Game/Action", [](Registry&) {}, "A2");
    Check(reg.Actions().size() == 1, "action vector updates in-place on hot reload");
    Check(reg.Actions()[0].shortcut == "A2", "action shortcut updated");

    reg.RegisterToggle("Game/Toggle", []() { return false; }, [](bool) {});
    reg.RegisterToggle("Game/Toggle", []() { return true; }, [](bool) {});
    Check(reg.Toggles().size() == 1, "toggle vector updates in-place on hot reload");
    Check(reg.Toggles()[0].getter(), "toggle getter updated");
  }

  std::cout << "[DebugMenuRegistry] Per-Project Persistence Serialization\n";
  {
    DebugMenuRegistry reg;
    reg.RegisterPanel({.id = "panel.a", .category = "Engine", .title = "A"});
    reg.RegisterPanel({.id = "panel.b", .category = "Engine", .title = "B"});
    reg.SetPanelOpen("panel.a", true);
    reg.SetPanelOpen("panel.b", false);

    const std::string serialized = reg.SerializeOpenStates();
    Check(!serialized.empty(), "serialized open states non-empty");

    DebugMenuRegistry freshReg;
    // Test restoring when panels registered after deserialize (e.g. Lua scripts loading later)
    freshReg.DeserializeOpenStates(serialized);
    freshReg.RegisterPanel({.id = "panel.a", .category = "Engine", .title = "A"});
    freshReg.RegisterPanel({.id = "panel.b", .category = "Engine", .title = "B"});
    Check(freshReg.IsPanelOpen("panel.a"), "persisted open state restored for panel.a (true)");
    Check(!freshReg.IsPanelOpen("panel.b"), "persisted open state restored for panel.b (false)");
  }

  std::cout << "[DebugMenuRegistry] ClearLuaOwned Lifecycle Safety\n";
  {
    DebugMenuRegistry reg;
    reg.RegisterPanel({.id = "cpp.panel", .category = "Engine", .title = "CPP", .isLuaOwned = false});
    reg.RegisterPanel({.id = "lua.panel", .category = "Game", .title = "LUA", .isLuaOwned = true});
    reg.RegisterAction("Game/LuaAction", [](Registry&) {}, "", true);
    reg.RegisterToggle("Game/LuaToggle", []() { return false; }, [](bool) {}, true);
    reg.RegisterWatch("LuaWatch", []() { return "0"; }, true);

    reg.SetPanelOpen("lua.panel", true);

    reg.ClearLuaOwned();

    Check(reg.FindPanel("cpp.panel") != nullptr, "C++ panel preserved after ClearLuaOwned");
    Check(reg.Actions().empty(), "Lua actions cleared");
    Check(reg.Toggles().empty(), "Lua toggles cleared");
    Check(reg.Watches().empty(), "Lua watches cleared");

    // Re-registering the Lua panel should restore its prior open state from the cache
    reg.RegisterPanel({.id = "lua.panel", .category = "Game", .title = "LUA", .isLuaOwned = true});
    Check(reg.IsPanelOpen("lua.panel"), "Lua panel open state restored after scene reload");
  }

  std::cout << "[DevModuleLuaBinding] Lua dev.* API Surface\n";
  {
    Game game;
    sol::state& lua = game.GetLua();
    lua.open_libraries(sol::lib::base, sol::lib::table, sol::lib::string);

    auto* reg = game.GetRegistry();
    reg->Set<DebugMenuRegistry>(DebugMenuRegistry());

    LuaModuleBinding<DevModule>::install(lua, game);

    Check(lua["dev"].valid() && lua["dev"].get_type() == sol::type::table, "dev table registered in Lua");

    const auto scriptResult = lua.safe_script(R"(
      local panel_opened = false
      dev.register_panel("test_lua_panel", {
        title = "Lua Panel",
        category = "Game",
        draw = function()
          panel_opened = true
        end
      })

      assert(not dev.is_panel_open("test_lua_panel"), "panel initially closed")
      dev.set_panel_open("test_lua_panel", true)
      assert(dev.is_panel_open("test_lua_panel"), "panel opened via Lua")

      local toggle_val = true
      dev.register_action("Game/ActionFromLua", function() end)
      dev.register_toggle("Game/ToggleFromLua", function() return toggle_val end, function(v) toggle_val = v end, "F9")
      dev.watch("LuaHP", function() return 100 end)
    )");

    Check(scriptResult.valid(), "Lua dev script executes without error");
    auto& debugReg = reg->Get<DebugMenuRegistry>();
    Check(debugReg.FindPanel("test_lua_panel") != nullptr, "Lua panel registered in DebugMenuRegistry");
    Check(debugReg.IsPanelOpen("test_lua_panel"), "Lua panel is open");
    Check(!debugReg.Actions().empty(), "Lua action registered in DebugMenuRegistry");
    Check(!debugReg.Toggles().empty(), "Lua toggle registered in DebugMenuRegistry");
    Check(debugReg.Toggles()[0].getter(), "Lua toggle getter returns initial true");
    debugReg.Toggles()[0].setter(false);
    Check(!debugReg.Toggles()[0].getter(), "Lua toggle setter updates state to false");
    Check(!debugReg.Watches().empty(), "Lua watch registered in DebugMenuRegistry");
    Check(debugReg.Watches()[0].valueFormatter() == "100", "Lua watch returns formatted string");

    reg->ValidateInvariants();
    Check(true, "registry invariants valid after DevModule execution");
  }

  std::cout << "[SystemProfilerTracker] Rolling Averages, P95, Peaks & Throttling\n";
  {
    Registry registry;
    registry.SetSystemTimingEnabled(true);

    struct DummyComp {
      int x = 0;
    };
    static_cast<void>(registry.RegisterSystem<DummyComp>([](const DummyComp&) {}));
    static_cast<void>(registry.RegisterSystem<DummyComp>([](const DummyComp&) {}));

    SystemProfilerTracker tracker(10, 0.25f);

    registry.Update(0.016f);
    tracker.RecordFrame(registry, 0.016f);

    const auto& snap1 = tracker.GetSnapshot();
    Check(snap1.systems.size() == 2, "snapshot tracks all registered systems");
    Check(snap1.avgUpdateMs >= 0.0, "snapshot computes average update ms");
    Check(!snap1.updateMsHistory.empty(), "snapshot records update history");

    double firstAvgA = snap1.systems[0].avgUs;

    // Record next frame with dt < refreshInterval; snapshot shouldn't recompute yet
    registry.Update(0.016f);
    tracker.RecordFrame(registry, 0.05f);
    const auto& snap2 = tracker.GetSnapshot();
    Check(snap2.systems[0].avgUs == firstAvgA, "snapshot values stay stable before refresh interval");

    // Advance past refresh interval
    registry.Update(0.016f);
    tracker.RecordFrame(registry, 0.25f);
    const auto& snap3 = tracker.GetSnapshot();
    Check(snap3.systems.size() == 2, "snapshot updated after refresh interval");

    // Test Pause
    tracker.SetPaused(true);
    Check(tracker.IsPaused(), "tracker pause state set");
    registry.Update(0.016f);
    tracker.RecordFrame(registry, 1.0f);
    Check(tracker.GetSnapshot().systems[0].avgUs == snap3.systems[0].avgUs, "paused tracker ignores frames");

    // Test Reset
    tracker.SetPaused(false);
    tracker.Reset();
    Check(tracker.GetSnapshot().systems.empty(), "reset clears snapshot");
  }

  std::cout << "[DebugMenuRegistry] Hovered Entity & Label Isolation\n";
  {
    DebugMenuRegistry reg;
    const Entity selectedEnt(42);
    const Entity hoveredEnt(99);
    reg.SelectEntity(selectedEnt);
    reg.SetHoveredEntity(hoveredEnt, "viewport_overflow | #hudBtn");
    Check(reg.GetHoveredEntity() == hoveredEnt, "hovered entity stored");
    Check(reg.GetHoveredEntityLabel() == "viewport_overflow | #hudBtn", "hovered label stored");
    Check(reg.GetSelectedEntity() == selectedEnt, "setting hover does not alter selected entity");
    reg.ClearHoveredEntity();
    Check(reg.GetHoveredEntity() == Entity{}, "ClearHoveredEntity clears entity");
    Check(reg.GetHoveredEntityLabel().empty(), "ClearHoveredEntity clears label");
    Check(reg.GetSelectedEntity() == selectedEnt, "clearing hover preserves selected entity");
  }

  std::cout << "[DebugMenuRegistry] Custom Categories & Toggle Shortcuts\n";
  {
    DebugMenuRegistry reg;
    reg.RegisterPanel({.id = "game.p", .category = "Game", .title = "G"});
    reg.RegisterPanel({.id = "combat.p", .category = "Combat", .title = "C"});
    reg.RegisterAction("Cheats/+500 Obols", [](Registry&) {});
    reg.RegisterToggle("World/Rings", []() { return false; }, [](bool) {}, false, "F2");
    reg.RegisterToggle("Cheats/GodMode", []() { return false; }, [](bool) {}, false, "F8");
    const auto custom = reg.CollectCustomCategories();
    Check(custom.size() == 2 && custom[0] == "Combat" && custom[1] == "Cheats",
          "CollectCustomCategories returns non-builtin categories in deterministic order");
    Check(reg.Toggles()[0].shortcut == "F2" && reg.Toggles()[1].shortcut == "F8", "RegisterToggle stores shortcut");
  }

  std::cout << "[DebugShortcut] Parsing & Matching\n";
  {
    const auto f1 = ParseDebugShortcut("F1");
    Check(f1.valid && !f1.ctrl && !f1.shift && !f1.alt && f1.key == SDLK_F1, "parses F1");
    const auto tilde = ParseDebugShortcut("~");
    Check(tilde.valid && tilde.shift && !tilde.ctrl && tilde.key == SDLK_GRAVE, "parses ~ as Shift+Grave");
    const auto ctrlShiftS = ParseDebugShortcut("Ctrl+Shift+S");
    Check(ctrlShiftS.valid && ctrlShiftS.ctrl && ctrlShiftS.shift && !ctrlShiftS.alt && ctrlShiftS.key == SDLK_S,
          "parses Ctrl+Shift+S");
    const auto ctrl1 = ParseDebugShortcut("Ctrl+1");
    Check(ctrl1.valid && ctrl1.ctrl && ctrl1.key == SDLK_1, "parses Ctrl+1");
    const auto altGrave = ParseDebugShortcut("Alt+`");
    Check(altGrave.valid && altGrave.alt && altGrave.key == SDLK_GRAVE, "parses Alt+`");
    const auto namedTab = ParseDebugShortcut("Tab");
    Check(namedTab.valid && namedTab.key == SDLK_TAB, "parses named SDL key Tab");
    Check(!ParseDebugShortcut("").valid && !ParseDebugShortcut("Ctrl+").valid && !ParseDebugShortcut("Bogus+A").valid &&
              !ParseDebugShortcut("NoSuchKeyName").valid && !ParseDebugShortcut("F99999999999").valid,
          "rejects empty, incomplete, overflowing, or unknown shortcuts");

    SDL_KeyboardEvent ev{};
    ev.key = SDLK_GRAVE;
    ev.scancode = SDL_SCANCODE_GRAVE;
    ev.mod = static_cast<SDL_Keymod>(SDL_KMOD_NONE);
    Check(!MatchesDebugShortcut(ev, tilde), "unshifted backtick does not match ~ shortcut");
    ev.mod = static_cast<SDL_Keymod>(SDL_KMOD_LSHIFT);
    Check(MatchesDebugShortcut(ev, tilde), "Shift+backtick matches ~ shortcut");

    SDL_KeyboardEvent evCtrl1{};
    evCtrl1.key = SDLK_1;
    evCtrl1.scancode = SDL_SCANCODE_1;
    evCtrl1.mod = static_cast<SDL_Keymod>(SDL_KMOD_LCTRL);
    Check(MatchesDebugShortcut(evCtrl1, ctrl1), "Ctrl+1 matches");
    evCtrl1.repeat = true;
    Check(!MatchesDebugShortcut(evCtrl1, ctrl1), "repeat event does not match shortcut");
#ifdef __APPLE__
    evCtrl1.repeat = false;
    evCtrl1.mod = static_cast<SDL_Keymod>(SDL_KMOD_LGUI);
    Check(MatchesDebugShortcut(evCtrl1, ctrl1), "macOS Cmd+1 matches Ctrl+1 shortcut");
#else
    SDL_KeyboardEvent evGuiF1{};
    evGuiF1.key = SDLK_F1;
    evGuiF1.scancode = SDL_SCANCODE_F1;
    evGuiF1.mod = static_cast<SDL_Keymod>(SDL_KMOD_LGUI);
    Check(!MatchesDebugShortcut(evGuiF1, f1), "non-Apple Super/Win+F1 does not match plain F1 shortcut");
#endif
  }

  std::cout << "[DebugLuaConsole] Structured Logger Filtering\n";
  {
    Logger::ClearHistory();
    Logger::Info("engine info");
    Logger::Warn("engine warn");
    Logger::Error("engine err");
    Logger::LogLua("raw lua print");
    Logger::InfoLua("lua info");
    Logger::WarnLua("lua warn");
    Logger::ErrorLua("lua err");

    int legacyCount = 0;
    Logger::ForEachHistory([&](const std::string&) { ++legacyCount; });
#ifndef OCTARINE_SHIPPED
    Check(legacyCount == 7, "ForEachHistory visits all structured history entries");
#else
    Check(legacyCount == 5, "ForEachHistory visits shipped history entries");
#endif

    int countAll = 0;
    int countErr = 0;
    int countWarn = 0;
    int countInfo = 0;
    int countLua = 0;
    Logger::ForEachHistoryEntry([&](const Logger::HistoryEntry& entry) {
      if (MatchesConsoleSeverity(entry, ConsoleSeverityFilter::All)) ++countAll;
      if (MatchesConsoleSeverity(entry, ConsoleSeverityFilter::Error)) ++countErr;
      if (MatchesConsoleSeverity(entry, ConsoleSeverityFilter::Warn)) ++countWarn;
      if (MatchesConsoleSeverity(entry, ConsoleSeverityFilter::Info)) ++countInfo;
      if (MatchesConsoleSeverity(entry, ConsoleSeverityFilter::Lua)) ++countLua;
    });
    Check(countErr == 2, "Error filter matches C++ Error + Lua Error");
    Check(countWarn == 2, "Warn filter matches C++ Warn + Lua Warn");
#ifndef OCTARINE_SHIPPED
    Check(countAll == 7, "All filter matches all 7 history entries");
    Check(countInfo == 3, "Info filter matches C++ Info + LogLua + InfoLua");
    Check(countLua == 4, "Lua filter matches LogLua + InfoLua + WarnLua + ErrorLua");
#else
    Check(countAll == 5, "All filter matches shipped Warn/Error/LogLua entries");
    Check(countInfo == 1, "Info filter matches LogLua in shipped builds");
    Check(countLua == 3, "Lua filter matches LogLua + WarnLua + ErrorLua in shipped builds");
#endif
  }

  return octarine::test::ReportSummary("DebugMenuRegistry");
}
