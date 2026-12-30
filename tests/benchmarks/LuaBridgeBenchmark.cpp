#include <benchmark/benchmark.h>

#include <cstddef>
#include <cstdint>
#include <glm/glm.hpp>
#include <sol/sol.hpp>
#include <string>
#include <vector>

#include "BenchCommon.h"
#include "Components/NameComponent.h"
#include "Components/PositionComponent.h"
#include "ECS/Registry.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "Lua/Bindings/RegisterAllBindings.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/LuaSchemaRegistry.h"
#include "Lua/LuaTableSaveCodec.h"
#include "Lua/Modules/EntityModuleLuaBinding.h"
#include "Systems/ScriptSystem.h"

namespace {

class BenchLuaBindingContext final : public LuaBindingContext {
 public:
  explicit BenchLuaBindingContext(Registry* registry) : registry_(registry) {
    config_.windowWidth = 1280;
    config_.windowHeight = 720;
    context_.config = &config_;
  }

  [[nodiscard]] Registry* GetRegistry() const override { return registry_; }
  [[nodiscard]] SDL_Renderer* GetRenderer() const override { return nullptr; }
  [[nodiscard]] EngineContext& GetContext() override { return context_; }

  void LoadScene(const std::string& /*scenePath*/) override {}
  void ReloadScene() override {}
  void StopScene() override {}
  void TrackSceneAssets(const std::vector<std::string>& /*assetIds*/) override {}

  [[nodiscard]] bool IsBakeMode() const override { return false; }
  void RecordBakeValidationFailures(const int /*failures*/) override {}
  [[nodiscard]] std::string GetProjectPath() const override { return {}; }
  std::string GetSaveDataPath() override { return {}; }
  void RequestQuit() override {}

 private:
  Registry* registry_ = nullptr;
  GameConfig config_{};
  EngineContext context_{};
};

void InitEntityBridgeLua(sol::state& lua, BenchLuaBindingContext& hostCtx) {
  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);
  RegisterAllLuaBindings();
  ScriptSystem scriptSystem;
  scriptSystem.CreateLuaBindings(lua);
  LuaModuleBinding<EntityModule>::install(lua, hostCtx);
}

void BM_LuaBridge_EntityPosRoundTrip(benchmark::State& state) {
  const auto n = static_cast<int>(state.range(0));
  Registry registry;
  BenchLuaBindingContext hostCtx(&registry);
  sol::state lua;
  InitEntityBridgeLua(lua, hostCtx);

  sol::table ents = lua.create_table(n, 0);
  for (int i = 0; i < n; ++i) {
    const Entity e =
        registry.CreateEntityWithBundle(PositionComponent{glm::vec2(static_cast<float>(i), static_cast<float>(i))});
    ents[i + 1] = e;
  }

  lua.script(R"LUA(
    function bench_pos_roundtrip(entities)
      local acc = 0.0
      for i = 1, #entities do
        local e = entities[i]
        local p = get_position(e)
        local nx = p.x + 0.5
        local ny = p.y + 0.25
        set_position(e, nx, ny)
        acc = acc + nx
      end
      return acc
    end
  )LUA");

  sol::protected_function roundtripFn = lua["bench_pos_roundtrip"];
  // Warm up JIT/caches and Lua stack growth before entering scopes.
  const sol::protected_function_result warm = roundtripFn(ents);
  if (!warm.valid()) {
    const sol::error err = warm;
    state.SkipWithError(err.what());
    return;
  }

  bench::AllocScope allocScope;
  bench::LuaMemoryScope luaScope(lua.lua_state());
  bench::HwCounterScope hwScope(static_cast<double>(n));

  for (auto _ : state) {
    const sol::protected_function_result res = roundtripFn(ents);
    auto acc = res.get<double>();
    benchmark::DoNotOptimize(acc);
  }

  allocScope.Stop();
  luaScope.Stop();
  hwScope.Stop();

  bench::ReportPerEntity(state, static_cast<double>(n));
  allocScope.Report(state);
  luaScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_LuaBridge_EntityPosRoundTrip)->Name("Misc/LuaBridge/EntityPosRoundTrip")->Arg(256)->Arg(1024);

void BM_LuaBridge_FindEntityByName(benchmark::State& state) {
  const auto n = static_cast<int>(state.range(0));
  Registry registry;
  BenchLuaBindingContext hostCtx(&registry);
  sol::state lua;
  InitEntityBridgeLua(lua, hostCtx);

  constexpr int kArchetypeSpread = 8;
  std::vector<Entity> spreadTags;
  spreadTags.reserve(static_cast<std::size_t>(kArchetypeSpread));
  for (int a = 0; a < kArchetypeSpread; ++a) {
    spreadTags.push_back(registry.TagId("lua_name_spread_" + std::to_string(a)));
  }

  for (int i = 0; i < n; ++i) {
    const Entity e = registry.CreateEntityWithBundle(PositionComponent{glm::vec2(static_cast<float>(i), 0.0F)},
                                                     NameComponent{"unit_" + std::to_string(i)});
    registry.AddTag(e, spreadTags[static_cast<std::size_t>(i % kArchetypeSpread)]);
  }

  const std::string targetName = "unit_" + std::to_string(n - 1);
  lua["target_name"] = targetName;
  lua.script(R"LUA(
    function bench_find_by_name(name)
      local e = find_entity_by_name(name)
      return e ~= nil and e:get_id() or 0
    end
  )LUA");

  sol::protected_function findFn = lua["bench_find_by_name"];
  const sol::protected_function_result warm = findFn(targetName);
  if (!warm.valid() || warm.get<std::uint64_t>() == 0U) {
    state.SkipWithError("find_entity_by_name failed to locate target entity");
    return;
  }

  bench::AllocScope allocScope;
  bench::LuaMemoryScope luaScope(lua.lua_state());
  bench::HwCounterScope hwScope(static_cast<double>(n));

  for (auto _ : state) {
    const sol::protected_function_result res = findFn(targetName);
    auto id = res.get<std::uint64_t>();
    benchmark::DoNotOptimize(id);
  }

  allocScope.Stop();
  luaScope.Stop();
  hwScope.Stop();

  bench::ReportPerEntity(state, static_cast<double>(n));
  allocScope.Report(state);
  luaScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_LuaBridge_FindEntityByName)->Name("Misc/LuaBridge/FindEntityByName")->Arg(256)->Arg(2048);

// Bidirectional sol::table marshaling across the C++/Lua boundary: C++ unpacks an N-record
// nested Lua array and builds a fresh N-record nested Lua summary table per iteration.
void BM_LuaBridge_TableMarshal(benchmark::State& state) {
  const auto n = static_cast<int>(state.range(0));
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);

  octarine::lua_schema::LuaSchemaRegistry::SetFunction(lua, "bench_marshal_table",
                                                       [](sol::this_state ts, const sol::table& input) -> sol::table {
                                                         sol::state_view view(ts);
                                                         const std::size_t count = input.size();
                                                         sol::table out = view.create_table(static_cast<int>(count), 1);
                                                         double totalHp = 0.0;
                                                         for (std::size_t i = 1; i <= count; ++i) {
                                                           const sol::table rec = input[i];
                                                           const int id = rec.get_or("id", 0);
                                                           const double x = rec.get_or("x", 0.0);
                                                           const double y = rec.get_or("y", 0.0);
                                                           const double hp = rec.get_or("hp", 0.0);
                                                           const bool active = rec.get_or("active", false);
                                                           const std::string tag = rec.get_or<std::string>("tag", "");
                                                           totalHp += active ? hp : 0.0;

                                                           sol::table mapped = view.create_table(0, 4);
                                                           mapped["id"] = id;
                                                           mapped["dist_sq"] = (x * x) + (y * y);
                                                           mapped["hp"] = hp;
                                                           mapped["tag"] = tag;
                                                           out[i] = mapped;
                                                         }
                                                         out["total_hp"] = totalHp;
                                                         return out;
                                                       });

  lua["record_count"] = n;
  lua.script(R"LUA(
    bench_records = {}
    for i = 1, record_count do
      bench_records[i] = {
        id = i,
        x = i * 1.25,
        y = i * 0.75,
        hp = 100.0 + (i % 50),
        active = (i % 2 == 0),
        tag = "tier_" .. tostring((i % 6) + 1),
      }
    end

    function bench_run_marshal(records)
      local out = bench_marshal_table(records)
      return out.total_hp
    end
  )LUA");

  sol::table records = lua["bench_records"];
  sol::protected_function runFn = lua["bench_run_marshal"];
  const sol::protected_function_result warm = runFn(records);
  if (!warm.valid()) {
    const sol::error err = warm;
    state.SkipWithError(err.what());
    return;
  }

  bench::AllocScope allocScope;
  bench::LuaMemoryScope luaScope(lua.lua_state());
  bench::HwCounterScope hwScope(static_cast<double>(n));

  for (auto _ : state) {
    const sol::protected_function_result res = runFn(records);
    auto totalHp = res.get<double>();
    benchmark::DoNotOptimize(totalHp);
  }

  allocScope.Stop();
  luaScope.Stop();
  hwScope.Stop();

  bench::ReportPerEntity(state, static_cast<double>(n));
  allocScope.Report(state);
  luaScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_LuaBridge_TableMarshal)->Name("Misc/LuaBridge/TableMarshal")->Arg(64)->Arg(256);

void BM_LuaBridge_SaveCodecRoundTrip(benchmark::State& state) {
  const auto n = static_cast<int>(state.range(0));
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);

  lua["unit_count"] = n;
  lua.script(R"LUA(
    save_payload = {
      schema = 3,
      seed = 101,
      map_preset = "16x16",
      stats = {
        credits = 48210,
        materials = 910,
        cleared = 3420,
        elapsed = 217.5,
        victory = false,
      },
      units = {},
    }
    for i = 1, unit_count do
      save_payload.units[i] = {
        id = i,
        tier = (i % 6) + 1,
        hp = 45.5 + (i % 20),
        x = (i * 17) % 2048,
        y = (i * 29) % 2048,
        raised = (i % 3 ~= 0),
        label = "unit_\"escaped\"_" .. tostring(i),
      }
    end
  )LUA");

  sol::table srcTable = lua["save_payload"];
  const octarine::LuaTableSaveCodec codec(lua);

  std::string encoded;
  std::string err;
  sol::table decoded;
  if (!codec.Encode(srcTable, encoded, &err) || !codec.Decode(encoded, 3U, decoded, &err)) {
    state.SkipWithError("LuaTableSaveCodec warmup failed: " + err);
    return;
  }
  const std::size_t payloadBytes = encoded.size();

  bench::AllocScope allocScope;
  bench::LuaMemoryScope luaScope(lua.lua_state());
  bench::HwCounterScope hwScope(static_cast<double>(n));

  for (auto _ : state) {
    encoded.clear();
    bool encOk = codec.Encode(srcTable, encoded, &err);
    bool decOk = codec.Decode(encoded, 3U, decoded, &err);
    benchmark::DoNotOptimize(encOk);
    benchmark::DoNotOptimize(decOk);
    benchmark::DoNotOptimize(encoded.size());
  }

  allocScope.Stop();
  luaScope.Stop();
  hwScope.Stop();

  state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) * static_cast<std::int64_t>(payloadBytes));
  bench::ReportPerEntity(state, static_cast<double>(n));
  allocScope.Report(state);
  luaScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_LuaBridge_SaveCodecRoundTrip)->Name("Misc/LuaBridge/SaveCodecRoundTrip")->Arg(64)->Arg(256);

}  // namespace
