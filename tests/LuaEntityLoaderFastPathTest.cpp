#include <cmath>
#include <cstddef>
#include <sol/sol.hpp>
#include <string>
#include <vector>

#include "Components/BoxColliderComponent.h"
#include "Components/EntityMaskComponent.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/NameComponent.h"
#include "Components/PivotComponent.h"
#include "Components/PositionComponent.h"
#include "Components/RotationComponent.h"
#include "Components/ScaleComponent.h"
#include "Components/SquarePrimitiveComponent.h"
#include "ECS/Registry.h"
#include "Engine/EngineBootstrap.h"
#include "General/Logger.h"
#include "Lua/Bindings/RegisterAllBindings.h"
#include "Lua/LuaEntityLoader.h"
#include "TestHarness.h"

using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

std::size_t CountSubtreeEntities(Registry& reg, const Entity root) {
  std::vector<Entity> stack;
  stack.push_back(root);
  std::size_t count = 0;
  while (!stack.empty()) {
    const Entity current = stack.back();
    stack.pop_back();
    ++count;
    for (const Entity child : reg.GetChildren(current)) {
      stack.push_back(child);
    }
  }
  return count;
}

std::size_t MeasureMaxDepth(Registry& reg, const Entity root) {
  std::vector<std::pair<Entity, std::size_t>> stack;
  stack.emplace_back(root, 0);
  std::size_t maxDepth = 0;
  while (!stack.empty()) {
    const auto [current, depth] = stack.back();
    stack.pop_back();
    if (depth > maxDepth) {
      maxDepth = depth;
    }
    for (const Entity child : reg.GetChildren(current)) {
      stack.emplace_back(child, depth + 1);
    }
  }
  return maxDepth;
}

void TestInvalidInputs(sol::state& lua) {
  std::cout << "[LuaEntityLoader fast path: invalid inputs]\n";
  Registry reg;
  const sol::table validTbl = lua.create_table();
  const sol::table invalidTbl;

  Check(!LuaEntityLoader::LoadEntityFromLua(nullptr, validTbl).has_value(), "null registry returns std::nullopt");
  Check(!LuaEntityLoader::LoadEntityFromLua(&reg, invalidTbl).has_value(), "invalid sol::table returns std::nullopt");
}

void TestFlatEntityFastPath(sol::state& lua) {
  std::cout << "[LuaEntityLoader fast path: flat 1-entity tables]\n";
  Registry reg;

  const sol::table flatDef = lua.script(R"LUA(
    return {
      name = "flat_unit",
      tag = "primary",
      tags = { "alpha", "beta" },
      entity_mask = 5,
      components = {
        transform = {
          position = { x = 12, y = 34 },
          scale = 2.0,
          rotation = 90,
          pivot = { x = 0.5, y = 0.5 },
        },
        square = { width = 16, height = 16 },
        box_collider = { width = 16, height = 16 },
      },
    }
  )LUA");

  const auto rootOpt = LuaEntityLoader::LoadEntityFromLua(&reg, flatDef);
  Check(rootOpt.has_value(), "flat entity table loads cleanly");
  if (!rootOpt) return;

  const Entity e = *rootOpt;
  CheckEq(reg.GetChildren(e).size(), std::size_t{0}, "flat entity has no children");
  Check(reg.HasComponent<NameComponent>(e), "flat entity attaches NameComponent");
  CheckEq(reg.GetComponent<NameComponent>(e).name, std::string("flat_unit"), "flat entity name matches");
  Check(reg.HasTag(e, "primary") && reg.HasTag(e, "alpha") && reg.HasTag(e, "beta"),
        "flat entity attaches tag and tags");
  Check(reg.HasComponent<EntityMaskComponent>(e), "flat entity attaches EntityMaskComponent");
  CheckEq(reg.GetComponent<EntityMaskComponent>(e).mask.to_ulong(), 5UL, "flat entity mask value matches");
  Check(reg.HasComponent<PositionComponent>(e), "flat entity attaches PositionComponent");
  Check(std::fabs(reg.GetComponent<PositionComponent>(e).value.x - 12.0F) < 1e-4F &&
            std::fabs(reg.GetComponent<PositionComponent>(e).value.y - 34.0F) < 1e-4F,
        "flat entity position matches");
  Check(reg.HasComponent<ScaleComponent>(e), "flat entity attaches ScaleComponent");
  Check(std::fabs(reg.GetComponent<ScaleComponent>(e).value.x - 2.0F) < 1e-4F, "flat entity scale matches");
  Check(reg.HasComponent<RotationComponent>(e), "flat entity attaches RotationComponent");
  Check(reg.HasComponent<PivotComponent>(e), "flat entity attaches PivotComponent");
  Check(reg.HasComponent<SquarePrimitiveComponent>(e), "flat entity attaches SquarePrimitiveComponent");
  Check(reg.HasComponent<BoxColliderComponent>(e), "flat entity attaches BoxColliderComponent");
  Check(reg.HasComponent<GlobalTransformComponent>(e), "flat entity initializes GlobalTransformComponent");

  // Empty entities table and non-table entities field must both produce a single flat entity.
  const sol::table emptyChildrenDef = lua.script(R"LUA(
    return { name = "empty_children", entities = {} }
  )LUA");
  const auto emptyOpt = LuaEntityLoader::LoadEntityFromLua(&reg, emptyChildrenDef);
  Check(emptyOpt.has_value() && reg.GetChildren(*emptyOpt).empty(),
        "empty entities = {} loads single entity with 0 children");

  const sol::table nonTableEntitiesDef = lua.script(R"LUA(
    return { name = "non_table_entities", entities = 42 }
  )LUA");
  const auto nonTblOpt = LuaEntityLoader::LoadEntityFromLua(&reg, nonTableEntitiesDef);
  Check(nonTblOpt.has_value() && reg.GetChildren(*nonTblOpt).empty(),
        "non-table entities field loads single entity with 0 children");
  reg.ValidateInvariants();
}

void TestNestedDagPrefabReuseAndOrdering(sol::state& lua) {
  std::cout << "[LuaEntityLoader fast path: nested DAG prefabs & child order]\n";
  Registry reg;

  const sol::table dagDef = lua.script(R"LUA(
    local shared_leaf = {
      name = "shared_leaf",
      components = {
        transform = { position = { x = 7, y = 9 } },
      },
    }
    local shared_branch = {
      name = "shared_branch",
      entities = { shared_leaf, shared_leaf },
    }
    return {
      name = "dag_root",
      entities = { shared_branch, shared_branch },
    }
  )LUA");

  const auto rootOpt = LuaEntityLoader::LoadEntityFromLua(&reg, dagDef);
  Check(rootOpt.has_value(), "DAG root loads cleanly");
  if (!rootOpt) return;

  CheckEq(CountSubtreeEntities(reg, *rootOpt), std::size_t{7},
          "shared branch+leaf DAG creates root + 2 branches + 4 leaves = 7 entities");
  const auto branches = reg.GetChildren(*rootOpt);
  CheckEq(branches.size(), std::size_t{2}, "DAG root has 2 branch children");
  Check(branches[0] != branches[1], "shared sibling branch instances are distinct entities");
  for (const Entity branch : branches) {
    const auto branchParent = reg.GetParent(branch);
    Check(branchParent.has_value() && *branchParent == *rootOpt, "branch parent points to root");
    const auto leaves = reg.GetChildren(branch);
    CheckEq(leaves.size(), std::size_t{2}, "each shared branch creates 2 leaf children");
    Check(leaves[0] != leaves[1], "shared sibling leaves are distinct entities");
    for (const Entity leaf : leaves) {
      const auto leafParent = reg.GetParent(leaf);
      Check(leafParent.has_value() && *leafParent == branch, "leaf parent points to its branch");
      Check(reg.HasComponent<PositionComponent>(leaf), "shared leaf attaches PositionComponent");
    }
  }

  // Verify declared array child order is preserved.
  const sol::table orderedDef = lua.script(R"LUA(
    return {
      name = "ordered_root",
      entities = {
        { name = "first" },
        { name = "second" },
        { name = "third" },
      },
    }
  )LUA");
  const auto orderedOpt = LuaEntityLoader::LoadEntityFromLua(&reg, orderedDef);
  Check(orderedOpt.has_value(), "ordered hierarchy loads cleanly");
  if (orderedOpt) {
    const auto kids = reg.GetChildren(*orderedOpt);
    CheckEq(kids.size(), std::size_t{3}, "ordered root has 3 children");
    if (kids.size() == 3) {
      CheckEq(reg.GetComponent<NameComponent>(kids[0]).name, std::string("first"), "child 0 is first");
      CheckEq(reg.GetComponent<NameComponent>(kids[1]).name, std::string("second"), "child 1 is second");
      CheckEq(reg.GetComponent<NameComponent>(kids[2]).name, std::string("third"), "child 2 is third");
    }
  }

  // Hash-keyed entities table (where table.size() == 0) must still load all child tables.
  const sol::table hashDef = lua.script(R"LUA(
    return {
      name = "hash_root",
      entities = {
        left = { name = "left_child" },
        right = { name = "right_child" },
      },
    }
  )LUA");
  const auto hashOpt = LuaEntityLoader::LoadEntityFromLua(&reg, hashDef);
  Check(hashOpt.has_value(), "hash-keyed entities table loads cleanly");
  if (hashOpt) {
    CheckEq(reg.GetChildren(*hashOpt).size(), std::size_t{2}, "hash-keyed entities creates both children");
  }
  reg.ValidateInvariants();
}

void TestDirectAndDeepCycleDetection(sol::state& lua) {
  std::cout << "[LuaEntityLoader fast path: direct depth-1 and deep depth-63 cycles]\n";
  Registry reg;

  // Direct self-cycle at depth 1.
  const sol::table selfCycle = lua.script(R"LUA(
    local r = { name = "self_root" }
    r.entities = { r }
    return r
  )LUA");
  const auto selfOpt = LuaEntityLoader::LoadEntityFromLua(&reg, selfCycle);
  Check(selfOpt.has_value(), "direct self-cycle terminates cleanly");
  if (selfOpt) {
    CheckEq(CountSubtreeEntities(reg, *selfOpt), std::size_t{1},
            "direct self-cycle creates only root and rejects depth-1 back-edge");
  }

  // Deep cycle at depth 63 (node at depth 63 links back to depth-0 root AND has a valid sibling at depth 64).
  const sol::table deepCycle = lua.script(R"LUA(
    local root = { name = "d0" }
    local cur = root
    for d = 1, 63 do
      local nxt = { name = "d" .. tostring(d) }
      cur.entities = { nxt }
      cur = nxt
    end
    cur.entities = { root, cur, { name = "valid_d64" } }
    return root
  )LUA");
  const auto deepOpt = LuaEntityLoader::LoadEntityFromLua(&reg, deepCycle);
  Check(deepOpt.has_value(), "deep depth-63 cycle terminates cleanly");
  if (deepOpt) {
    // 64 chain nodes (d0..d63) + 1 valid sibling leaf at depth 64 = 65 entities; both cycle edges rejected.
    CheckEq(CountSubtreeEntities(reg, *deepOpt), std::size_t{65},
            "depth-63 back-edges to root and self rejected while valid depth-64 sibling still loads");
    CheckEq(MeasureMaxDepth(reg, *deepOpt), std::size_t{64}, "deep cycle valid sibling reaches depth 64");
  }
  reg.ValidateInvariants();
}

void TestDepthBoundary64Vs65(sol::state& lua) {
  std::cout << "[LuaEntityLoader fast path: depth boundary 64 allowed vs 65 rejected]\n";
  Registry reg;

  const sol::table depth64 = lua.script(R"LUA(
    local root = { name = "n0" }
    local cur = root
    for d = 1, 64 do
      local nxt = { name = "n" .. tostring(d) }
      cur.entities = { nxt }
      cur = nxt
    end
    return root
  )LUA");
  const auto d64Opt = LuaEntityLoader::LoadEntityFromLua(&reg, depth64);
  Check(d64Opt.has_value(), "depth-64 hierarchy loads cleanly");
  if (d64Opt) {
    CheckEq(CountSubtreeEntities(reg, *d64Opt), std::size_t{65}, "depth-64 chain creates all 65 entities (d0..d64)");
    CheckEq(MeasureMaxDepth(reg, *d64Opt), std::size_t{64}, "depth-64 chain reaches exact max depth 64");
  }

  const sol::table depth65 = lua.script(R"LUA(
    local root = { name = "m0" }
    local cur = root
    for d = 1, 65 do
      local nxt = { name = "m" .. tostring(d) }
      cur.entities = { nxt }
      cur = nxt
    end
    return root
  )LUA");
  const auto d65Opt = LuaEntityLoader::LoadEntityFromLua(&reg, depth65);
  Check(d65Opt.has_value(), "depth-65 hierarchy terminates cleanly");
  if (d65Opt) {
    CheckEq(CountSubtreeEntities(reg, *d65Opt), std::size_t{65},
            "depth-65 node is rejected cleanly (65 entities m0..m64 created)");
    CheckEq(MeasureMaxDepth(reg, *d65Opt), std::size_t{64}, "depth-65 chain stops at max depth 64");
  }
  reg.ValidateInvariants();
}

void TestEntityCountCapAndNonTableChildren(sol::state& lua) {
  std::cout << "[LuaEntityLoader fast path: entity count cap & non-table children]\n";

  // Compact DAG whose expansion exceeds kMaxEntitiesPerLoad (1 + 128 + 128*140 = 18,049 > 16,384).
  {
    Registry reg;
    const sol::table hugeDag = lua.script(R"LUA(
      local leaf = { name = "cap_leaf", components = {} }
      local leaves = {}
      for i = 1, 140 do
        leaves[i] = leaf
      end
      local branch = { name = "cap_branch", components = {}, entities = leaves }
      local branches = {}
      for i = 1, 128 do
        branches[i] = branch
      end
      return { name = "cap_root", components = {}, entities = branches }
    )LUA");
    const auto capOpt = LuaEntityLoader::LoadEntityFromLua(&reg, hugeDag);
    Check(capOpt.has_value(), "entity-cap DAG terminates cleanly");
    if (capOpt) {
      CheckEq(CountSubtreeEntities(reg, *capOpt), LuaEntityLoader::kMaxEntitiesPerLoad,
              "entity creation stops cleanly at exact kMaxEntitiesPerLoad (16384)");
    }
    reg.ValidateInvariants();
  }

  // Non-table children at both root and nested levels must be skipped without aborting valid entries.
  {
    Registry reg;
    const sol::table malformed = lua.script(R"LUA(
      return {
        name = "mal_root",
        entities = {
          123,
          "not_a_table",
          true,
          {
            name = "valid_child",
            entities = {
              false,
              999,
              { name = "valid_grandchild" },
            },
          },
          3.14,
        },
      }
    )LUA");
    const auto malOpt = LuaEntityLoader::LoadEntityFromLua(&reg, malformed);
    Check(malOpt.has_value(), "malformed non-table children hierarchy loads cleanly");
    if (malOpt) {
      CheckEq(CountSubtreeEntities(reg, *malOpt), std::size_t{3},
              "non-table children skipped while valid child and grandchild load");
      const auto kids = reg.GetChildren(*malOpt);
      CheckEq(kids.size(), std::size_t{1}, "root has 1 valid child");
      if (kids.size() == 1) {
        CheckEq(reg.GetComponent<NameComponent>(kids[0]).name, std::string("valid_child"), "valid child name matches");
        const auto grandkids = reg.GetChildren(kids[0]);
        CheckEq(grandkids.size(), std::size_t{1}, "valid child has 1 valid grandchild");
        if (grandkids.size() == 1) {
          CheckEq(reg.GetComponent<NameComponent>(grandkids[0]).name, std::string("valid_grandchild"),
                  "valid grandchild name matches");
        }
      }
    }
    reg.ValidateInvariants();
  }
}

}  // namespace

OCTARINE_TEST_SUITE(LuaEntityLoaderFastPathTest) {
  Logger::Init();

  sol::state lua;
  engine_bootstrap::InstallLuaLibraries(lua);
  RegisterAllLuaBindings();

  TestInvalidInputs(lua);
  TestFlatEntityFastPath(lua);
  TestNestedDagPrefabReuseAndOrdering(lua);
  TestDirectAndDeepCycleDetection(lua);
  TestDepthBoundary64Vs65(lua);
  TestEntityCountCapAndNonTableChildren(lua);

  return octarine::test::ReportSummary("LuaEntityLoaderFastPathTest");
}
