#include <glm/glm.hpp>
#include <sol/sol.hpp>
#include <string>

#include "Components/PositionComponent.h"
#include "ECS/Registry.h"
#include "Engine/EngineBootstrap.h"
#include "Game/Game.h"
#include "General/Logger.h"
#include "Lua/Bindings/InputSystemLuaBinding.h"
#include "Lua/Bindings/LuaBinding.h"
#include "Lua/Bindings/RegisterAllBindings.h"
#include "Lua/Modules/RegisterAllModules.h"
#include "Systems/InputSystem.h"
#include "Systems/ScriptSystem.h"
#include "TestHarness.h"

using octarine::test::Check;

namespace {

bool ExpectLuaError(sol::state& lua, const std::string& script) {
  const auto res = lua.safe_script(script, sol::script_pass_on_error);
  return !res.valid();
}

void TestSol2ArgumentTypeCheckingInAllBuildModes(sol::state& lua) {
  std::cout << "[Lua fuzz regression: sol2 safe function calls & usertype checks]\n";

  // Regression for null-deref SEGV in optimized builds when SOL_ALL_SAFETIES_ON was not defined:
  // passing nil or wrong types to sol2-bound functions taking userdata/Entity/table/string
  // must raise a clean Lua error instead of dereferencing null.
  Check(ExpectLuaError(lua, "registry.get_box_collider(nil)"),
        "registry.get_box_collider(nil) raises clean Lua error instead of null-deref SEGV");
  Check(ExpectLuaError(lua, "registry.get_position(12345)"),
        "registry.get_position(12345) raises clean Lua error on wrong argument type");
  Check(ExpectLuaError(lua, "registry.get_position(vec2.new(1, 2))"),
        "registry.get_position(vec2) raises clean Lua error on wrong userdata type");
  Check(ExpectLuaError(lua, "registry.has_position(nil)"), "registry.has_position(nil) raises clean Lua error");
  Check(ExpectLuaError(lua, "set_position(nil, 1, 2)"), "set_position(nil, 1, 2) raises clean Lua error");
  Check(ExpectLuaError(lua, "set_name({}, 'bad')"), "set_name({}, 'bad') raises clean Lua error");
  Check(ExpectLuaError(lua, "load_entity(nil)"), "load_entity(nil) raises clean Lua error");
  Check(ExpectLuaError(lua, "local e = vec2.new('not_a_number', {})"),
        "vec2.new with wrong argument types raises clean Lua error");
  Check(ExpectLuaError(lua, "entity.get_id(nil)"), "entity.get_id(nil) raises clean Lua error on invalid self");
}

void TestSetSimSeedNonFiniteAndOutOfRange(sol::state& lua) {
  std::cout << "[Lua fuzz regression: set_sim_seed NaN/Inf/out-of-range]\n";

  // Regression for float-cast-overflow UB in set_sim_seed when casting NaN, +/-Inf, or values
  // outside int64_t range from double.
  const auto res = lua.safe_script(R"LUA(
    set_sim_seed(0/0)
    set_sim_seed(1/0)
    set_sim_seed(-1/0)
    set_sim_seed(1e30)
    set_sim_seed(-1e30)
    set_sim_seed(-0.0)
    set_sim_seed(42)
  )LUA",
                                   sol::script_pass_on_error);
  Check(res.valid(), "set_sim_seed handles NaN, +/-Inf, huge values, and -0.0 without UB");
}

void TestTilemapFieldMapNonFiniteAndHugeNumbers(sol::state& lua) {
  std::cout << "[Lua fuzz regression: tilemap.load_data non-finite and huge field values]\n";

  // Regression for float-cast-overflow UB when std::floor(+/-inf) or huge doubles are cast to
  // int64_t without finiteness and range checks in tilemap field maps.
  const auto res = lua.safe_script(R"LUA(
    local ok = tilemap.load_data({
      templates = {
        {
          id = "edge_fields",
          fields = { pos_inf = 1/0, neg_inf = -1/0, nan_val = 0/0, huge = 1e30, neg_huge = -1e30, exact = 42 },
          props = {
            { id = "p1", fields = { bad = -1/0, big = 1e25, ok_int = -7 } }
          }
        }
      }
    })
    assert(ok == true)
    tilemap.unload()
  )LUA",
                                   sol::script_pass_on_error);
  Check(res.valid(), "tilemap.load_data handles +/-Inf, NaN, and huge numbers in fields without UB");
}

void TestLuaEntityLoaderCyclicAndMalformedTrees(sol::state& lua, Registry* reg) {
  std::cout << "[Lua fuzz regression: LuaEntityLoader cyclic & malformed entities tables]\n";

  // Regression for unbounded traversal on cyclic `entities` tables and non-table entries inside
  // `entities`. Also verifies shared non-cyclic sibling prefabs work cleanly.
  const auto res = lua.safe_script(R"LUA(
    -- Direct self-cycle must terminate cleanly without hanging or OOM.
    local cyc = { name = "cyc_root" }
    cyc.entities = { cyc }
    cyc_ent = load_entity(cyc)
    assert(cyc_ent ~= nil)

    -- 2-node mutual cycle must terminate cleanly.
    local a = { name = "cyc_a" }
    local b = { name = "cyc_b", entities = { a } }
    a.entities = { b }
    mut_ent = load_entity(a)
    assert(mut_ent ~= nil)

    -- Malformed non-table entries inside `entities` must be skipped safely.
    mal_ent = load_entity({ name = "mal_root", entities = { 123, "bad", true, { name = "valid_child" } } })
    assert(mal_ent ~= nil)
    mal_kids = get_entity_children(mal_ent)
    assert(#mal_kids == 1)

    -- Shared non-cyclic sibling prefab table (DAG) must still create both children.
    local leaf = { name = "shared_leaf" }
    dag_ent = load_entity({ name = "dag_root", entities = { leaf, leaf } })
    assert(dag_ent ~= nil)
    dag_kids = get_entity_children(dag_ent)
    assert(#dag_kids == 2)
  )LUA",
                                   sol::script_pass_on_error);
  Check(res.valid(), "load_entity handles cyclic trees, non-table children, and shared sibling DAGs safely");
  if (reg != nullptr) {
    reg->ValidateInvariants();
  }
}

void TestTilemapWorldCoordBoundsAndSafeOptionalInts(sol::state& lua) {
  std::cout << "[Lua fuzz regression: tilemap coords & sol::optional<Integral> NaN/Inf UB]\n";

  // Regression for world-coordinate integer overflow in TilemapMath and sol2 float-cast-overflow
  // UB when NaN, +/-Inf, or out-of-range doubles are passed to integer-expecting Lua bindings.
  const auto res = lua.safe_script(R"LUA(
    -- Tilemap collision query functions with huge and non-finite coordinates + non-finite mask
    tilemap.load_data({
      tile_size = 16,
      templates = { { id = "t0", collisions = {1, 0, 1, 0} } }
    })
    local _ = tilemap.get_tile_at(1e15, -1e15)
    local _ = tilemap.get_tile_at(0/0, 1/0)
    local _ = tilemap.is_solid_at(1e15, 0, 0/0)
    local _ = tilemap.is_solid_at(0, 0, -1/0)
    assert(tilemap.is_padded_solid_at(1e15, 0, 16, 0/0) == false)
    assert(tilemap.is_padded_solid_at(0, 0, 0/0, -1/0) == false)
    assert(tilemap.is_padded_solid_at(0, 0, 1/0) == false)
    assert(tilemap.is_padded_solid_at(0, 0, -1/0) == false)
    assert(tilemap.is_padded_solid_at(9.99999e6, 0, 1e5) == false)
    local _, _, _, _, _, _, _ = tilemap.raycast(1e15, -1e15, 1/0, 0/0, 0/0)
    local _, _ = tilemap.resolve_circle(1e15, -1e15, 10, 0/0)
    local _, _ = tilemap.resolve_aabb(1e15, -1e15, 10, 10, 1/0)
    tilemap.set_stitch_mode("toroidal", 0/0)
    tilemap.set_stitch_mode("toroidal", -1/0)
    tilemap.unload()

    -- Materials optional integer parameters, handle args, and bloom fields with NaN / +/-Inf / huge doubles
    local _ = materials.create(0/0)
    local _ = materials.create(1/0)
    local _ = materials.create(1e30)
    local _ = materials.reload_shader(0/0)
    local _ = materials.reload_shader(-1/0)
    materials.set_world_post_process(1, 0/0)
    materials.set_world_post_process(1, -1/0)
    materials.set_world_post_process(1, 1/0)
    materials.set_world_post_process(1, 1e30)
    materials.set_bloom({ extract = 0/0, blur_h = -1/0, blur_v = 1/0, composite = 1e30, max_layer = 0/0 })
    materials.load_shader("sh", { samplers = 0/0, uniform_buffers = -1/0 })

    -- Entity mask and settings setters with NaN / +/-Inf / huge doubles
    local _ = load_entity({ name = "bad_mask_top", entity_mask = 1/0 })
    local _ = load_entity({ name = "bad_mask_comp", components = { entity_mask = 0/0 } })
    local _ = load_entity({ name = "bad_mask_huge", entity_mask = 1e30 })
    settings.define("fuzz_num", 0)
    settings.set("fuzz_num", 0/0)
    settings.set("fuzz_num", 1/0)
    settings.set("fuzz_num", 1e30)
    settings.set("fps_target", 0/0)
    settings.set("window_width", 1/0)
    settings.set("display_index", 1e30)

    -- Game/Particle/Dev optional integer parameters with NaN / +/-Inf
    local _, _ = get_display_size(0/0)
    local _ = get_display_modes(-1/0)
    local _ = set_custom_cursor("missing.png", 0/0, 1/0)
    particles.burst(1, 0, 0, { layer = 0/0, clip_id = -1/0 })
    particles.spawn(1, 0, 0, { layer = 1/0, clip_id = 0/0 })
  )LUA",
                                   sol::script_pass_on_error);
  Check(res.valid(), "tilemap queries and optional-integer Lua bindings handle NaN/Inf/huge floats without UB");
}

void TestSafeGetOptionalValueUsertype(sol::state& lua, Registry* registry) {
  std::cout << "[Lua binding regression: SafeGetOptionalValue<Entity> with const T& default]\n";

  const Entity fallback = registry->CreateEntity();
  const Entity explicitTarget = registry->CreateEntity();

  sol::table tbl = lua.create_table();
  tbl["target"] = explicitTarget;

  const auto gotPresent = LuaComponentHelpers::SafeGetOptionalValue<Entity>(tbl, "target", fallback);
  const auto gotFallback = LuaComponentHelpers::SafeGetOptionalValue<Entity>(tbl, "missing", fallback);
  Check(gotPresent == explicitTarget, "SafeGetOptionalValue<Entity> returns stored usertype value");
  Check(gotFallback == fallback, "SafeGetOptionalValue<Entity> returns fallback default when key is absent");
  registry->ValidateInvariants();
}

void TestRegistryIsAliveRawCFunctionSafety(sol::state& lua, Registry* registry) {
  std::cout << "[Lua fuzz regression: registry.is_alive raw lua_CFunction safety]\n";

  const Entity liveEnt = registry->CreateEntityWithBundle(PositionComponent{glm::vec2(1.0F, 2.0F)});
  const Entity deadEnt = registry->CreateEntity();
  registry->BlamEntity(deadEnt);
  registry->Update(0.016F);
  const Entity recycledEnt = registry->CreateEntity();

  lua["alive_probe_live"] = liveEnt;
  lua["alive_probe_dead"] = deadEnt;
  lua["alive_probe_recycled"] = recycledEnt;

  // Push a raw full userdata with NO metatable and a lightuserdata to test adversarial inputs.
  lua_State* L = lua.lua_state();
  lua_newuserdatauv(L, 16, 0);
  lua_setglobal(L, "alive_probe_raw_ud");
  int dummyAnchor = 0;
  lua_pushlightuserdata(L, &dummyAnchor);
  lua_setglobal(L, "alive_probe_light_ud");

  const auto res = lua.safe_script(R"LUA(
    assert(registry.is_alive(alive_probe_live) == true)
    assert(registry.is_alive(alive_probe_live, "extra_ignored") == true)
    assert(registry.is_alive(alive_probe_dead) == false)
    assert(registry.is_alive(alive_probe_recycled) == true)
    assert(registry.is_alive() == false)
    assert(registry.is_alive(nil) == false)
    assert(registry.is_alive(12345) == false)
    assert(registry.is_alive(0/0) == false)
    assert(registry.is_alive("not_an_entity") == false)
    assert(registry.is_alive(true) == false)
    assert(registry.is_alive({}) == false)
    assert(registry.is_alive(vec2.new(1, 2)) == false)
    assert(registry.is_alive(registry.try_get_position(alive_probe_live)) == false)
    assert(registry.is_alive(alive_probe_raw_ud) == false)
    assert(registry.is_alive(alive_probe_light_ud) == false)
    alive_probe_live = nil
    alive_probe_dead = nil
    alive_probe_recycled = nil
    alive_probe_raw_ud = nil
    alive_probe_light_ud = nil
  )LUA",
                                   sol::script_pass_on_error);
  Check(res.valid(), "registry.is_alive raw lua_CFunction handles valid, stale, nil, missing, and adversarial args");

  registry->BlamEntity(liveEnt);
  registry->BlamEntity(recycledEnt);
  registry->Update(0.016F);
  registry->ValidateInvariants();
}

}  // namespace

OCTARINE_TEST_SUITE(LuaBindingsFuzzRegressionTest) {
  Logger::Init();

  Game game;
  sol::state& lua = game.GetLua();
  engine_bootstrap::InstallLuaLibraries(lua);
  RegisterAllLuaBindings();

  ScriptSystem scriptSystem;
  scriptSystem.CreateLuaBindings(lua);
  RegisterAllLuaModules(lua, game);

  InputSystem inputSystem;
  LuaSystemBinding<InputSystem>::bind(lua, inputSystem);

  TestSol2ArgumentTypeCheckingInAllBuildModes(lua);
  TestSetSimSeedNonFiniteAndOutOfRange(lua);
  TestTilemapFieldMapNonFiniteAndHugeNumbers(lua);
  TestLuaEntityLoaderCyclicAndMalformedTrees(lua, game.GetRegistry());
  TestTilemapWorldCoordBoundsAndSafeOptionalInts(lua);
  TestSafeGetOptionalValueUsertype(lua, game.GetRegistry());
  TestRegistryIsAliveRawCFunctionSafety(lua, game.GetRegistry());

  return octarine::test::ReportSummary("LuaBindingsFuzzRegressionTest");
}
