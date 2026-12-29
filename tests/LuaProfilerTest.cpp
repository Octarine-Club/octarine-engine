// Unit tests for LuaProfiler, ScriptSystem/LuaSchemaRegistry profiling hooks,
// Lua profiling bindings, and boot-time OCTARINE_LUA_GC_MODE / OCTARINE_LUA_GC_PARAMS config.
//
// Compiled in two CTest targets:
//   1. OctarineLuaProfilerTest (OCTARINE_PROFILING defined): tests active profiler,
//      nested scopes, ScriptSystem/ScriptPresentationSystem callbacks, flat-slot sol2
//      tracking + top-N sorting, Lua GC delta/sweep tracking, JSON/summary export,
//      runtime disable no-op safety, and LuaGcConfig parsing/application.
//   2. OctarineLuaProfilerStubTest (default build flags, links octarine_engine): tests
//      compile-time stub no-op behavior when OCTARINE_PROFILING is undefined, plus
//      end-to-end GameModuleLuaBinding helpers (perf_scope_begin/end, perf_lua_dump_summary,
//      perf_lua_is_active, get_monotonic_ns) and EngineBootstrap GC wiring.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sol/sol.hpp>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "Components/NameComponent.h"
#include "Components/ScriptComponent.h"
#include "ECS/Context.h"
#include "ECS/Registry.h"
#include "General/EnvVar.h"
#include "General/Logger.h"
#include "General/LuaGcConfig.h"
#include "General/LuaProfiler.h"
#include "Lua/LuaSchemaRegistry.h"
#include "Systems/ScriptSystem.h"
#include "TestHarness.h"

#ifdef OCTARINE_LUA_PROFILER_CORE_TEST
#include <nlohmann/json.hpp>
#else
#include "Engine/EngineBootstrap.h"
#include "Game/EngineContext.h"
#include "Game/Game.h"
#include "Game/GameConfig.h"
#endif

using octarine::LuaGcConfigResult;
using octarine::LuaGcMode;
using octarine::LuaProfiler;
using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

class ScopedEnvVar {
 public:
  ScopedEnvVar(std::string name, const std::optional<std::string>& value)
      : name_(std::move(name)), previous_(octarine::GetEnvOpt(name_.c_str())) {
    Apply(value);
  }

  ~ScopedEnvVar() { Apply(previous_); }

  ScopedEnvVar(const ScopedEnvVar&) = delete;
  ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
  ScopedEnvVar(ScopedEnvVar&&) = delete;
  ScopedEnvVar& operator=(ScopedEnvVar&&) = delete;

 private:
  void Apply(const std::optional<std::string>& value) const {
#ifdef _MSC_VER
    _putenv_s(name_.c_str(), value.has_value() ? value->c_str() : "");
#else
    if (value.has_value()) {
      setenv(name_.c_str(), value->c_str(), 1);
    } else {
      unsetenv(name_.c_str());
    }
#endif
  }

  std::string name_;
  std::optional<std::string> previous_;
};

void TestLuaGcConfigParsingAndApplication() {
  std::cout << "[LuaGcConfig: env parsing, validation & live lua_gc]\n";

  // 1. Default unset -> generational, no params, no warnings
  {
    const LuaGcConfigResult cfg = octarine::ParseLuaGcConfig(std::nullopt, std::nullopt);
    Check(cfg.mode == LuaGcMode::Generational, "unset mode defaults to generational");
    Check(!cfg.modeFromEnv, "unset mode has modeFromEnv == false");
    Check(!cfg.modeInvalid, "unset mode is valid");
    CheckEq(cfg.paramCount, std::size_t{0}, "unset params has paramCount == 0");
    Check(!cfg.paramsInvalid, "unset params is valid");
    Check(cfg.warning.empty(), "unset config emits no warning");
  }

  // 2. Generational mode + 3 valid params (with whitespace and mixed case).
  // Note: Lua 5.5 stores GC params in an 8-bit floating-point representation (luaO_codeparam),
  // so 25, 100, and 75 round-trip identically without quantization drift.
  {
    const LuaGcConfigResult cfg = octarine::ParseLuaGcConfig(std::string("  GeN "), std::string(" 25, 100 , 75 "));
    Check(cfg.mode == LuaGcMode::Generational, "trimmed mixed-case 'GeN' parses as generational");
    Check(cfg.modeFromEnv, "explicit mode sets modeFromEnv");
    Check(!cfg.modeInvalid && !cfg.paramsInvalid, "valid gen params accepted");
    CheckEq(cfg.paramCount, std::size_t{3}, "parsed 3 generational params");
    CheckEq(cfg.params[0], 25, "gen param[0] minormul == 25");
    CheckEq(cfg.params[1], 100, "gen param[1] majorminor == 100");
    CheckEq(cfg.params[2], 75, "gen param[2] minormajor == 75");

    sol::state lua;
    lua.open_libraries(sol::lib::base);
    Check(octarine::ApplyLuaGcConfig(lua.lua_state(), cfg), "ApplyLuaGcConfig succeeds for gen");
    CheckEq(lua_gc(lua.lua_state(), LUA_GCPARAM, LUA_GCPMINORMUL, -1), 25, "Lua 5.5 LUA_GCPMINORMUL updated to 25");
    CheckEq(lua_gc(lua.lua_state(), LUA_GCPARAM, LUA_GCPMAJORMINOR, -1), 100,
            "Lua 5.5 LUA_GCPMAJORMINOR updated to 100");
    CheckEq(lua_gc(lua.lua_state(), LUA_GCPARAM, LUA_GCPMINORMAJOR, -1), 75, "Lua 5.5 LUA_GCPMINORMAJOR updated to 75");
  }

  // 3. Incremental mode + 3 valid params + live Lua 5.5 mode switch check
  {
    const LuaGcConfigResult cfg = octarine::ParseLuaGcConfig(std::string("inc"), std::string("200,150,15"));
    Check(cfg.mode == LuaGcMode::Incremental, "'inc' parses as incremental");
    Check(!cfg.modeInvalid && !cfg.paramsInvalid, "valid inc params accepted");
    CheckEq(cfg.paramCount, std::size_t{3}, "parsed 3 incremental params");
    CheckEq(cfg.params[0], 200, "inc param[0] pause == 200");
    CheckEq(cfg.params[1], 150, "inc param[1] stepmul == 150");
    CheckEq(cfg.params[2], 15, "inc param[2] stepsize == 15");

    sol::state lua;
    lua.open_libraries(sol::lib::base);
    Check(octarine::ApplyLuaGcConfig(lua.lua_state(), cfg), "ApplyLuaGcConfig succeeds for inc");
    // Calling LUA_GCINC again returns the previous mode, confirming incremental mode was active.
    CheckEq(lua_gc(lua.lua_state(), LUA_GCINC), LUA_GCINC, "Lua 5.5 switched into incremental GC mode");
    CheckEq(lua_gc(lua.lua_state(), LUA_GCPARAM, LUA_GCPPAUSE, -1), 200, "Lua 5.5 LUA_GCPPAUSE updated to 200");
    CheckEq(lua_gc(lua.lua_state(), LUA_GCPARAM, LUA_GCPSTEPMUL, -1), 150, "Lua 5.5 LUA_GCPSTEPMUL updated to 150");
    CheckEq(lua_gc(lua.lua_state(), LUA_GCPARAM, LUA_GCPSTEPSIZE, -1), 15, "Lua 5.5 LUA_GCPSTEPSIZE updated to 15");
  }

  // 4. Partial param list (1 or 2 params) accepted cleanly
  {
    const LuaGcConfigResult cfg = octarine::ParseLuaGcConfig(std::string("incremental"), std::string("300"));
    Check(cfg.mode == LuaGcMode::Incremental, "'incremental' alias accepted");
    Check(!cfg.paramsInvalid, "1-param partial list accepted");
    CheckEq(cfg.paramCount, std::size_t{1}, "paramCount == 1 for single param");
    CheckEq(cfg.params[0], 300, "param[0] == 300");
  }

  // 5. Malformed mode rejected safely with warning and fallback to generational
  {
    const LuaGcConfigResult cfg = octarine::ParseLuaGcConfig(std::string("turbo_gc"), std::string("20,50,70"));
    Check(cfg.modeInvalid, "unknown GC mode marked invalid");
    Check(cfg.mode == LuaGcMode::Generational, "unknown GC mode falls back to generational");
    CheckEq(cfg.paramCount, std::size_t{0}, "invalid mode skips params");
    Check(!cfg.warning.empty(), "unknown GC mode produces warning");
  }

  // 6. Malformed & out-of-range param strings rejected cleanly
  const std::vector<std::string> badParams = {
      ",",          "20,,70", "20,abc,70", "20.5,50,70", "20,50,70,90", "-5,50,70", "0,50,70",
      "5000,50,70",  // exceeds gen minormul max (1000)
      "20,50,",
  };
  for (const auto& raw : badParams) {
    const LuaGcConfigResult cfg = octarine::ParseLuaGcConfig(std::string("gen"), raw);
    Check(cfg.paramsInvalid, "malformed/out-of-range params rejected: '" + raw + "'");
    CheckEq(cfg.paramCount, std::size_t{0}, "rejected params reset paramCount to 0: '" + raw + "'");
    Check(!cfg.warning.empty(), "rejected params produce warning: '" + raw + "'");
  }

  // 7. Live ConfigureLuaGcFromEnv with env vars
  {
    const ScopedEnvVar modeGuard("OCTARINE_LUA_GC_MODE", std::string("inc"));
    const ScopedEnvVar paramsGuard("OCTARINE_LUA_GC_PARAMS", std::string("300,150,14"));
    sol::state lua;
    lua.open_libraries(sol::lib::base);
    octarine::ConfigureLuaGcFromEnv(lua.lua_state());
#ifndef OCTARINE_SHIPPED
    CheckEq(lua_gc(lua.lua_state(), LUA_GCINC), LUA_GCINC, "ConfigureLuaGcFromEnv applies inc mode from env");
    CheckEq(lua_gc(lua.lua_state(), LUA_GCPARAM, LUA_GCPPAUSE, -1), 300, "ConfigureLuaGcFromEnv applies pause=300");
#endif
  }

  // 8. Live ConfigureLuaGcFromEnv rejects malformed env safely without crashing
  {
    const ScopedEnvVar modeGuard("OCTARINE_LUA_GC_MODE", std::string("bad_mode"));
    const ScopedEnvVar paramsGuard("OCTARINE_LUA_GC_PARAMS", std::string("not,a,number"));
    sol::state lua;
    lua.open_libraries(sol::lib::base);
    octarine::ConfigureLuaGcFromEnv(lua.lua_state());
    CheckEq(lua_gc(lua.lua_state(), LUA_GCGEN), LUA_GCGEN, "malformed env falls back safely to LUA_GCGEN");
  }
}

#ifdef OCTARINE_LUA_PROFILER_CORE_TEST

void BusySpinUs(const std::uint64_t micros) {
  const std::uint64_t start = octarine::NowMonotonicNs();
  const std::uint64_t target = start + micros * 1000ULL;
  while (octarine::NowMonotonicNs() < target) {
    std::this_thread::yield();
  }
}

int SampleRawLuaCFunction(lua_State* L) {
  const lua_Integer v = luaL_optinteger(L, 1, 0);
  lua_pushinteger(L, v * 2);
  return 1;
}

void TestNestedScopesAndMismatchSafety() {
  std::cout << "[LuaProfiler: nested scopes, self time & mismatch safety]\n";
  auto& prof = LuaProfiler::Instance();
  prof.Reset();
  prof.Enable(true);

  sol::state lua;
  lua.open_libraries(sol::lib::base);

  prof.BeginFrame(lua.lua_state());
  {
    prof.BeginScope("outer");
    BusySpinUs(150);
    prof.BeginScope("inner");
    BusySpinUs(350);
    prof.EndScope("inner");
    prof.EndScope("outer");
  }
  // Mismatched pop on empty stack and mismatched inner name must not crash.
  prof.EndScope("nonexistent");
  prof.BeginScope("parent_mismatch");
  prof.BeginScope("leaked_child");
  prof.EndScope("parent_mismatch");  // unwinds leaked_child + parent_mismatch
  prof.EndFrame(lua.lua_state());

  const auto snap = prof.CaptureSnapshot();
  CheckEq(snap.frameCount, std::uint64_t{1}, "recorded 1 frame");
  Check(snap.mismatchedScopePops >= 2, "mismatched pops tracked safely");

  const LuaProfiler::ScopeStats* outer = nullptr;
  const LuaProfiler::ScopeStats* inner = nullptr;
  for (const auto& s : snap.scopes) {
    if (s.name == "outer") outer = &s;
    if (s.name == "inner") inner = &s;
  }
  Check(outer != nullptr && inner != nullptr, "both outer and inner scopes recorded");
  if (outer != nullptr && inner != nullptr) {
    CheckEq(outer->calls, std::uint64_t{1}, "outer calls == 1");
    CheckEq(inner->calls, std::uint64_t{1}, "inner calls == 1");
    CheckEq(outer->maxDepth, std::uint32_t{1}, "outer maxDepth == 1");
    CheckEq(inner->maxDepth, std::uint32_t{2}, "inner maxDepth == 2");
    Check(outer->totalNs >= inner->totalNs, "outer inclusive totalNs >= inner totalNs");
    Check(outer->selfNs < outer->totalNs, "outer selfNs excludes inner child time");
    Check(inner->totalNs > 0 && inner->AvgUs() > 0.0, "inner totalNs and avgUs > 0");
  }

  prof.Enable(false);
  prof.Reset();
}

void TestScriptSystemAndPresentationProfiling() {
  std::cout << "[LuaProfiler: ScriptSystem & ScriptPresentationSystem callbacks]\n";
  auto& prof = LuaProfiler::Instance();
  prof.Reset();
  prof.Enable(true);

  sol::state lua;
  lua.open_libraries(sol::lib::base);
  lua.new_usertype<Entity>("entity", "get_id", &Entity::GetId);
  lua.set_function("prof_begin", [](const std::string_view name) { LuaProfiler::Instance().BeginScope(name); });
  lua.set_function("prof_end", [](const std::string_view name) { LuaProfiler::Instance().EndScope(name); });

  Registry reg;
  const Entity namedEnt = reg.CreateEntity();
  reg.AddComponent(namedEnt, NameComponent("expedition_controller"));

  const Entity pathEnt = reg.CreateEntity();
  const Entity anonEnt = reg.CreateEntity();

  lua.script(R"LUA(
    function make_script(tag)
      local s = { count = 0, tag = tag }
      function s.on_fixed_update(self, e, dt)
        prof_begin("sub_" .. self.tag)
        local acc = 0
        for i = 1, 200 do acc = acc + i end
        self.count = self.count + acc
        prof_end("sub_" .. self.tag)
      end
      function s.on_frame_update(self, e, dt)
        self.count = self.count + 1
      end
      return s
    end
    t_named = make_script("named")
    t_path = make_script("path")
    t_anon = make_script("anon")
  )LUA");

  sol::table tNamed = lua["t_named"];
  sol::table tPath = lua["t_path"];
  sol::table tAnon = lua["t_anon"];

  ScriptComponent scNamed(tNamed, sol::lua_nil, sol::lua_nil, sol::lua_nil, sol::lua_nil, "scripts/ignored_by_name.lua",
                          tNamed["on_fixed_update"], tNamed["on_frame_update"]);
  ScriptComponent scPath(tPath, tPath["on_fixed_update"], sol::lua_nil, sol::lua_nil, sol::lua_nil,
                         "scripts/scenes/expedition.lua", sol::lua_nil, sol::lua_nil);
  ScriptComponent scAnon(tAnon, tAnon["on_fixed_update"], sol::lua_nil, sol::lua_nil, sol::lua_nil, "", sol::lua_nil,
                         sol::lua_nil);

  ScriptSystem scriptSys;
  ScriptPresentationSystem presSys;

  prof.BeginFrame(lua.lua_state());
  ContextFacade ctx(&reg, 0.016F, nullptr, nullptr);
  ctx.SetEntity(namedEnt);
  scriptSys(ctx, scNamed);
  presSys(ctx, scNamed);

  ctx.SetEntity(pathEnt);
  scriptSys(ctx, scPath);

  ctx.SetEntity(anonEnt);
  scriptSys(ctx, scAnon);
  prof.EndFrame(lua.lua_state());

  const auto snap = prof.CaptureSnapshot();
  bool foundNamedFixed = false;
  bool foundNamedFrame = false;
  bool foundPathUpdate = false;
  bool foundAnonUpdate = false;
  const std::string expectedAnon = "entity#" + std::to_string(anonEnt.GetId());

  for (const auto& s : snap.scripts) {
    if (s.name == "expedition_controller" && s.callback == "fixed_update") {
      foundNamedFixed = (s.calls == 1 && s.totalNs > 0 && s.framesActive == 1);
    } else if (s.name == "expedition_controller" && s.callback == "frame_update") {
      foundNamedFrame = (s.calls == 1);
    } else if (s.name == "scripts/scenes/expedition.lua" && s.callback == "update") {
      foundPathUpdate = (s.calls == 1);
    } else if (s.name == expectedAnon && s.callback == "update") {
      foundAnonUpdate = (s.calls == 1);
    }
  }

  Check(foundNamedFixed, "NameComponent key recorded for ScriptSystem fixed_update");
  Check(foundNamedFrame, "NameComponent key recorded for ScriptPresentationSystem frame_update");
  Check(foundPathUpdate, "sourcePath fallback key recorded when NameComponent absent");
  Check(foundAnonUpdate, "entity#<id> fallback key recorded when NameComponent and sourcePath absent");

  prof.Enable(false);
  prof.Reset();
}

void TestSol2FlatSlotTrackingAndTopN() {
  std::cout << "[LuaProfiler: LuaSchemaRegistry flat-slot sol2 counters & top-25]\n";
  using octarine::lua_schema::LuaSchemaRegistry;

  auto& prof = LuaProfiler::Instance();
  prof.Reset();
  prof.Enable(true);
  prof.SetSolTimingEnabled(true);

  sol::state lua;
  lua.open_libraries(sol::lib::base);

  // Register 30 table bindings to verify top-25 cap and sorting.
  sol::table hordeTbl = lua.create_named_table("horde");
  for (int i = 0; i < 30; ++i) {
    const std::string fnName = "fn_" + std::to_string(i);
    LuaSchemaRegistry::SetFunction(hordeTbl, "horde", fnName, [i](const int x) -> int { return x + i; });
  }
  LuaSchemaRegistry::SetFunction(hordeTbl, "horde", "get_combat_stats", []() -> int {
    BusySpinUs(40);
    return 42;
  });

  // Also test sol::overload_set and raw lua_CFunction wrapping!
  LuaSchemaRegistry::SetFunction(
      lua, "overloaded_fn",
      sol::overload([](const int a) -> int { return a + 1; }, [](const int a, const int b) -> int { return a + b; }));
  LuaSchemaRegistry::SetFunction(lua, "raw_c_fn", &SampleRawLuaCFunction);

  prof.BeginFrame(lua.lua_state());
  lua.script(R"LUA(
    for i = 0, 29 do
      local f = horde["fn_" .. i]
      for k = 1, (i + 1) do
        assert(f(1) == 1 + i)
      end
    end
    for k = 1, 10 do
      assert(horde.get_combat_stats() == 42)
    end
    assert(overloaded_fn(5) == 6)
    assert(overloaded_fn(5, 7) == 12)
    assert(raw_c_fn(21) == 42)
  )LUA");
  prof.EndFrame(lua.lua_state());

  const auto snap = prof.CaptureSnapshot(25);
  CheckEq(snap.topSolByCalls.size(), std::size_t{25}, "topSolByCalls capped at 25 entries");
  CheckEq(snap.topSolByTime.size(), std::size_t{25}, "topSolByTime capped at 25 entries");
  if (!snap.topSolByCalls.empty()) {
    CheckEq(snap.topSolByCalls.front().name, std::string("horde.fn_29"), "highest call count binding is horde.fn_29");
    CheckEq(snap.topSolByCalls.front().calls, std::uint64_t{30}, "horde.fn_29 recorded 30 calls");
    CheckEq(snap.topSolByCalls.front().maxFrameCalls, std::uint64_t{30}, "horde.fn_29 maxFrameCalls == 30");
  }
  if (!snap.topSolByTime.empty()) {
    CheckEq(snap.topSolByTime.front().name, std::string("horde.get_combat_stats"),
            "highest totalNs binding is horde.get_combat_stats");
    CheckEq(snap.topSolByTime.front().calls, std::uint64_t{10}, "horde.get_combat_stats recorded 10 calls");
    Check(snap.topSolByTime.front().totalNs > 0, "horde.get_combat_stats totalNs > 0");
  }

  // Verify overloaded_fn and raw_c_fn both tracked on the full snapshot.
  const auto fullSnap = prof.CaptureSnapshot(100);
  bool sawOverload = false;
  bool sawRawC = false;
  for (const auto& s : fullSnap.topSolByCalls) {
    if (s.name == "overloaded_fn" && s.calls == 2) sawOverload = true;
    if (s.name == "raw_c_fn" && s.calls == 1) sawRawC = true;
  }
  Check(sawOverload, "sol::overload_set shared flat slot recorded both overload calls");
  Check(sawRawC, "raw lua_CFunction wrapper recorded call count");

  // Verify Reset() preserves slot IDs so existing bound closures continue counting without re-binding.
  prof.Reset();
  prof.SetSolTimingEnabled(false);
  prof.BeginFrame(lua.lua_state());
  lua.script("assert(horde.get_combat_stats() == 42)");
  prof.EndFrame(lua.lua_state());
  const auto postResetSnap = prof.CaptureSnapshot(25);
  CheckEq(postResetSnap.topSolByCalls.size(), std::size_t{1}, "post-Reset existing bound closure still records calls");
  if (!postResetSnap.topSolByCalls.empty()) {
    CheckEq(postResetSnap.topSolByCalls.front().name, std::string("horde.get_combat_stats"),
            "post-Reset slot name preserved");
    CheckEq(postResetSnap.topSolByCalls.front().calls, std::uint64_t{1}, "post-Reset call count == 1");
    CheckEq(postResetSnap.topSolByCalls.front().totalNs, std::uint64_t{0},
            "SetSolTimingEnabled(false) records 0 ns while still counting calls");
  }

  prof.SetSolTimingEnabled(true);
  prof.Enable(false);
  prof.Reset();
}

void TestGcTrackingAndJsonSummaryExport() {
  std::cout << "[LuaProfiler: GC sweep tracking, JSON schema & DumpOnShutdown]\n";
  auto& prof = LuaProfiler::Instance();
  prof.Reset();
  prof.Enable(true);

  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table, sol::lib::string);

  // Frame 1: allocate significant Lua garbage to force positive memory growth,
  // while also exercising scripts, ScopedLuaScope, sol2 slots, and JSON control-char escaping.
  const std::string escapedScopeName = std::string("alloc_quote\"\\slash\nline\b\f\r\t") + std::string(1, '\x01');
  const std::uint32_t solSlotA = prof.RegisterSolSlot("json_test.alpha");
  const std::uint32_t solSlotB = prof.RegisterSolSlot("json_test.beta");
  Check(solSlotA != LuaProfiler::kInvalidSolSlot && solSlotB != LuaProfiler::kInvalidSolSlot,
        "registered sol2 slots for JSON/summary export");

  prof.BeginFrame(lua.lua_state());
  {
    LuaProfiler::ScopedScriptCallback rawCb("json_script_a", 1, "update");
    LuaProfiler::ScopedScriptCallback movedCb(std::move(rawCb));
    (void)movedCb;
    const LuaProfiler::ScopedLuaScope scopedInner("scoped_raii_inner");
    (void)scopedInner;
    const LuaProfiler::ScopedSolCall solCallA(solSlotA);
    (void)solCallA;
    prof.BeginScope(escapedScopeName);
    lua.script(R"LUA(
      local junk = {}
      for i = 1, 2000 do
        junk[i] = string.rep("x", 128) .. tostring(i)
      end
      _G.__keep_junk = junk
    )LUA");
    prof.EndScope(escapedScopeName);
  }
  {
    const LuaProfiler::ScopedScriptCallback cbB("", 42, "");
    (void)cbB;
    const LuaProfiler::ScopedSolCall solCallB(solSlotB);
    (void)solCallB;
  }
  prof.EndFrame(lua.lua_state());

  // Frame 2: release references and trigger a GC sweep drop.
  prof.BeginFrame(lua.lua_state());
  lua.script("_G.__keep_junk = nil");
  lua_gc(lua.lua_state(), LUA_GCCOLLECT);
  prof.EndFrame(lua.lua_state());

  const auto snap = prof.CaptureSnapshot();
  CheckEq(snap.frameCount, std::uint64_t{2}, "GC test recorded 2 frames");
  Check(snap.gc.peakLuaBytes > 0, "GC peakLuaBytes > 0");
  Check(snap.gc.gcSweepDropFrames >= 1, "GC sweep drop frame detected on negative delta");
  Check(snap.gc.totalReclaimedBytes > 0, "GC totalReclaimedBytes > 0");
  Check(snap.gc.lastFrameDeltaBytes < 0, "GC lastFrameDeltaBytes < 0 on sweep frame");

  // Validate JSON output parses cleanly with nlohmann::json (including escaped scope name).
  const auto tempDir = std::filesystem::temp_directory_path() / "octarine_lua_profiler_test";
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  const std::string outPath = (tempDir / "nested" / "lua_profile.json").string();

  Check(prof.DumpJson(outPath), "DumpJson writes to nested output path");
  {
    std::ifstream in(outPath);
    Check(in.is_open(), "dumped JSON file is readable");
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto parsed = nlohmann::json::parse(ss.str());
    CheckEq(parsed.at("schema_version").get<int>(), 1, "JSON schema_version == 1");
    CheckEq(parsed.at("frames").get<std::uint64_t>(), std::uint64_t{2}, "JSON frames == 2");
    Check(parsed.at("gc").at("peak_lua_kb").get<double>() > 0.0, "JSON gc.peak_lua_kb > 0");
    Check(parsed.at("gc").at("sweep_drop_frames").get<std::uint64_t>() >= 1, "JSON gc.sweep_drop_frames >= 1");
    Check(parsed.at("scripts").is_array() && parsed.at("scripts").size() >= 2U, "JSON scripts array populated");
    Check(parsed.at("scopes").is_array() && parsed.at("scopes").size() >= 2U, "JSON scopes array populated");
    const bool sawEscapedScope = std::ranges::any_of(
        parsed.at("scopes"),
        [&escapedScopeName](const nlohmann::json& sc) { return sc.at("name").get<std::string>() == escapedScopeName; });
    Check(sawEscapedScope, "JSON string escaping round-trips quotes, backslashes, control chars");
    Check(parsed.at("top_sol_by_calls").is_array() && parsed.at("top_sol_by_calls").size() >= 2U,
          "JSON top_sol_by_calls populated");
    Check(parsed.at("top_sol_by_time").is_array() && parsed.at("top_sol_by_time").size() >= 2U,
          "JSON top_sol_by_time populated");
  }

  // Validate human-readable FormatSummary includes Scripts, Scopes, and Top Sol2 sections.
  const std::string summary = prof.FormatSummary();
  Check(summary.find("LuaProfiler Summary") != std::string::npos, "FormatSummary contains header");
  Check(summary.find("GC: peak=") != std::string::npos, "FormatSummary contains GC line");
  Check(summary.find("Scripts (") != std::string::npos, "FormatSummary contains Scripts section");
  Check(summary.find("Scopes (") != std::string::npos, "FormatSummary contains Scopes section");
  Check(summary.find("Top Sol2 Bindings by Calls") != std::string::npos, "FormatSummary contains Sol2 section");
  Check(!prof.DumpJson(""), "DumpJson rejects empty path");
  Check(!prof.DumpJson(tempDir.string()), "DumpJson returns false when target path is an existing directory");

  // Validate DumpOnShutdown honors OCTARINE_LUA_PROFILE_OUT.
  const std::string shutdownPath = (tempDir / "shutdown_profile.json").string();
  prof.SetOutputPath(shutdownPath);
  prof.DumpOnShutdown();
  Check(std::filesystem::exists(shutdownPath), "DumpOnShutdown writes configured OCTARINE_LUA_PROFILE_OUT file");

  // Validate InitializeFromEnv toggles active state + output path cleanly.
  {
    const ScopedEnvVar profEnv("OCTARINE_LUA_PROFILE", std::string("1"));
    const ScopedEnvVar outEnv("OCTARINE_LUA_PROFILE_OUT", shutdownPath);
    prof.InitializeFromEnv();
    Check(LuaProfiler::IsActive(), "OCTARINE_LUA_PROFILE=1 enables profiler");
    CheckEq(prof.GetOutputPath(), shutdownPath, "OCTARINE_LUA_PROFILE_OUT sets output path");
  }
  {
    const ScopedEnvVar profEnv("OCTARINE_LUA_PROFILE", std::string("0"));
    const ScopedEnvVar outEnv("OCTARINE_LUA_PROFILE_OUT", shutdownPath);
    prof.InitializeFromEnv();
    Check(!LuaProfiler::IsActive(), "OCTARINE_LUA_PROFILE=0 keeps profiler disabled even with OUT set");
  }

  {
    const ScopedEnvVar profEnv("OCTARINE_LUA_PROFILE", std::string("true"));
    const ScopedEnvVar solEnv("OCTARINE_LUA_PROFILE_SOL_TIMING", std::string("false"));
    prof.InitializeFromEnv();
    Check(LuaProfiler::IsActive(), "OCTARINE_LUA_PROFILE=true enables profiler");
    Check(!LuaProfiler::IsSolTimingEnabled(), "OCTARINE_LUA_PROFILE_SOL_TIMING=false disables sol timing");
  }
  {
    const ScopedEnvVar profEnv("OCTARINE_LUA_PROFILE", std::nullopt);
    const ScopedEnvVar outEnv("OCTARINE_LUA_PROFILE_OUT", shutdownPath);
    const ScopedEnvVar solEnv("OCTARINE_LUA_PROFILE_SOL_TIMING", std::string("1"));
    prof.InitializeFromEnv();
    Check(LuaProfiler::IsActive(), "OCTARINE_LUA_PROFILE_OUT alone enables profiler");
    Check(LuaProfiler::IsSolTimingEnabled(), "OCTARINE_LUA_PROFILE_SOL_TIMING=1 re-enables sol timing");
  }

  std::filesystem::remove_all(tempDir, ec);
  prof.SetOutputPath("");
  prof.Enable(false);
  prof.Reset();
  Check(!prof.HasRecordedData(), "HasRecordedData is false after Reset");
  prof.DumpOnShutdown();
}

void TestEdgeCasesAndUnwindPaths() {
  std::cout << "[LuaProfiler: edge cases, long script keys, and stack unwinds]\n";
  auto& prof = LuaProfiler::Instance();
  prof.Reset();
  prof.Enable(true);

  CheckEq(prof.RegisterSolSlot(""), LuaProfiler::kInvalidSolSlot, "RegisterSolSlot rejects empty name");
  prof.RecordSolCall(LuaProfiler::kInvalidSolSlot, 123ULL);
  Check(!prof.HasRecordedData(), "invalid sol slot call records no data");

  const std::uint32_t solOnlySlot = prof.RegisterSolSlot("edge.sol_only");
  prof.RecordSolCall(solOnlySlot, 50ULL);
  Check(prof.HasRecordedData(), "HasRecordedData detects sol-only activity");
  prof.Reset();

  // Long script label (>256 bytes) exercises heap key construction, and EndFrame(nullptr) unwinds open scopes.
  const std::string longLabel(300U, 's');
  prof.BeginFrame(nullptr);
  prof.BeginScriptCallback(longLabel, 7U, "update");
  prof.BeginScope("");
  prof.BeginScope("unclosed_inner");
  prof.EndScope("nonexistent_scope");
  prof.EndScriptCallback();
  prof.BeginScope("left_open_at_end_frame");
  prof.EndFrame(nullptr);

  // Calling EndScriptCallback with no open script frame is a safe no-op.
  prof.EndScriptCallback();

  const auto snap = prof.CaptureSnapshot();
  CheckEq(snap.frameCount, std::uint64_t{1}, "edge-case frame recorded");
  Check(snap.mismatchedScopePops >= 3U, "mismatched pops counted across EndScope, EndScriptCallback, and EndFrame");
  Check(!snap.scripts.empty(), "long script label recorded");

  // Also verify raw lua_CFunction bindings raising luaL_error unwind safely under C longjmp
  // (no non-trivial C++ destructor across box->fn(L)) and that successful calls still record.
  sol::state lua;
  lua.open_libraries(sol::lib::base);
  sol::table tbl = lua.create_named_table("cfunc_test");
  const auto rawErrFn = [](lua_State* L) -> int { return luaL_error(L, "expected test error"); };
  const auto rawOkFn = [](lua_State* L) -> int {
    lua_pushinteger(L, 7);
    return 1;
  };
  octarine::lua_schema::LuaSchemaRegistry::SetFunction(tbl, "cfunc_test", "raise_err",
                                                       static_cast<lua_CFunction>(rawErrFn));
  octarine::lua_schema::LuaSchemaRegistry::SetFunction(tbl, "cfunc_test", "ok_val",
                                                       static_cast<lua_CFunction>(rawOkFn));
  const auto pcallRes =
      lua.safe_script("ok_ret = cfunc_test.ok_val(); err_ok = pcall(cfunc_test.raise_err)", sol::script_pass_on_error);
  Check(pcallRes.valid(), "pcall around profiled lua_CFunction raising luaL_error succeeds cleanly");
  CheckEq(lua["ok_ret"].get<int>(), 7, "profiled lua_CFunction returns expected value");
  CheckEq(lua["err_ok"].get<bool>(), false, "pcall caught luaL_error from profiled lua_CFunction");

  prof.Enable(false);
  prof.Reset();
}

void TestDisabledRuntimeNoopSafety() {
  std::cout << "[LuaProfiler: runtime disabled no-op safety]\n";
  auto& prof = LuaProfiler::Instance();
  prof.Reset();
  prof.Enable(false);

  sol::state lua;
  lua.open_libraries(sol::lib::base);

  prof.BeginFrame(lua.lua_state());
  prof.BeginScope("should_not_record");
  prof.EndScope("should_not_record");
  {
    const LuaProfiler::ScopedScriptCallback sc("ignored_script", 1, "fixed_update");
    (void)sc;
  }
  prof.EndFrame(lua.lua_state());

  const auto snap = prof.CaptureSnapshot();
  CheckEq(snap.frameCount, std::uint64_t{0}, "disabled profiler records 0 frames");
  Check(snap.scripts.empty(), "disabled profiler records 0 scripts");
  Check(snap.scopes.empty(), "disabled profiler records 0 scopes");
  Check(snap.topSolByCalls.empty(), "disabled profiler records 0 sol2 calls");
}

#else

void TestRuntimeLuaBindingsAndStubBehavior() {
  std::cout << "[LuaProfiler: GameModuleLuaBinding helpers & stub parity]\n";
  Game game;
  sol::state& lua = game.GetLua();
  engine_bootstrap::InstallLuaLibraries(lua);
  EngineContext engineCtx{};
  engine_bootstrap::InstallCoreSingletons(*game.GetRegistry(), engineCtx, 1280, 720, false, &lua);
  engine_bootstrap::RegisterAllComponentBindings();
  ScriptSystem scriptSys;
  scriptSys.CreateLuaBindings(lua);
  engine_bootstrap::InstallLuaModules(lua, game);

#ifdef OCTARINE_PROFILING
  Check(LuaProfiler::IsCompiledIn(), "profiling build reports LuaProfiler::IsCompiledIn() == true");
  auto& prof = LuaProfiler::Instance();
  prof.Reset();
  prof.Enable(true);
#else
  Check(!LuaProfiler::IsCompiledIn(), "non-profiling build reports LuaProfiler::IsCompiledIn() == false");
  Check(!LuaProfiler::IsActive(), "non-profiling build reports LuaProfiler::IsActive() == false");
  // Exercise no-op C++ stubs directly to guarantee compile-time zero-overhead parity.
  auto& prof = LuaProfiler::Instance();
  prof.Enable(true);
  prof.BeginFrame(lua.lua_state());
  prof.BeginScope("noop_scope");
  prof.EndScope("noop_scope");
  prof.EndFrame(lua.lua_state());
  CheckEq(prof.FormatSummary(), std::string{}, "stub FormatSummary returns empty string");
  CheckEq(prof.FormatJson(), std::string{}, "stub FormatJson returns empty string");
  CheckEq(prof.GetOutputPath(), std::string{}, "stub GetOutputPath returns empty string");
  Check(!prof.HasRecordedData(), "stub HasRecordedData returns false");
  Check(!prof.DumpJson("/tmp/should_not_be_created.json"), "stub DumpJson returns false");
#endif

  const auto r = lua.safe_script(R"LUA(
    t1 = get_monotonic_ns()
    perf_scope_begin("lua_test_scope")
    local s = 0
    for i = 1, 500 do s = s + i end
    perf_scope_end("lua_test_scope")
    t2 = get_monotonic_ns()
    active_flag = perf_lua_is_active()
    summary_str = perf_lua_dump_summary()
  )LUA",
                                 sol::script_pass_on_error);
  Check(r.valid(), "Lua profiling helpers execute cleanly without #ifdef guards");

  const auto t1 = lua["t1"].get<std::int64_t>();
  const auto t2 = lua["t2"].get<std::int64_t>();
  Check(t1 > 0, "get_monotonic_ns() returns positive timestamp");
  Check(t2 >= t1, "get_monotonic_ns() is monotonically non-decreasing");

#ifdef OCTARINE_PROFILING
  CheckEq(lua["active_flag"].get<bool>(), true, "perf_lua_is_active() returns true when enabled");
  Check(lua["summary_str"].get<std::string>().find("lua_test_scope") != std::string::npos,
        "perf_lua_dump_summary() includes recorded Lua scope");
  prof.Enable(false);
  prof.Reset();
#else
  CheckEq(lua["active_flag"].get<bool>(), false, "perf_lua_is_active() returns false when OCTARINE_PROFILING is off");
  CheckEq(lua["summary_str"].get<std::string>(), std::string{},
          "perf_lua_dump_summary() returns empty string when OCTARINE_PROFILING is off");
#endif
}

#endif

}  // namespace

int main() {
  try {
    Logger::Init();
    octarine::test::ResetFailures();

    TestLuaGcConfigParsingAndApplication();

#ifdef OCTARINE_LUA_PROFILER_CORE_TEST
    TestNestedScopesAndMismatchSafety();
    TestScriptSystemAndPresentationProfiling();
    TestSol2FlatSlotTrackingAndTopN();
    TestGcTrackingAndJsonSummaryExport();
    TestEdgeCasesAndUnwindPaths();
    TestDisabledRuntimeNoopSafety();
    return octarine::test::ReportSummary("LuaProfilerTest");
#else
    TestRuntimeLuaBindingsAndStubBehavior();
    return octarine::test::ReportSummary("LuaProfilerStubTest");
#endif
  } catch (const std::exception& e) {
    std::cerr << "Unhandled exception in LuaProfilerTest: " << e.what() << "\n";
    return 1;
  } catch (...) {
    std::cerr << "Unhandled unknown exception in LuaProfilerTest\n";
    return 1;
  }
}
