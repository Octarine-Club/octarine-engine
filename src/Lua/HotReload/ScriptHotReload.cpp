#include "ScriptHotReload.h"

#ifndef OCTARINE_SHIPPED

#include <filesystem>
#include <system_error>

#include "Components/ScriptComponent.h"
#include "ECS/Query.h"
#include "ECS/Registry.h"
#include "General/Logger.h"
#include "Lua/Bindings/LuaBinding.h"

namespace {
constexpr const char* kImportCacheKey = "__octarine_import_cache";

std::string Canonicalize(const std::string& absPath) {
  std::error_code ec;
  auto canon = std::filesystem::weakly_canonical(std::filesystem::path(absPath), ec);
  if (ec) {
    return absPath;
  }
  return canon.string();
}

std::vector<std::string> FindMatchingImportCacheKeys(const sol::table& cache, const std::string& changedPath) {
  std::vector<std::string> keys;
  const std::string norm = std::filesystem::path(changedPath).lexically_normal().string();
  std::error_code ec;
  const auto changedCanon = std::filesystem::weakly_canonical(changedPath, ec);
  for (const auto& [k, _] : cache) {
    if (!k.is<std::string>()) continue;
    const std::string keyStr = k.as<std::string>();
    if (keyStr == changedPath || keyStr == norm) {
      keys.push_back(keyStr);
      continue;
    }
    if (!ec) {
      std::error_code kEc;
      if (std::filesystem::weakly_canonical(keyStr, kEc) == changedCanon && !kEc) {
        keys.push_back(keyStr);
      }
    }
  }
  return keys;
}

void MergeTableInPlace(sol::table rootOld, sol::table rootNew) {
  std::unordered_set<const void*> visited;
  std::vector<std::pair<sol::table, sol::table>> worklist;
  worklist.emplace_back(std::move(rootOld), std::move(rootNew));
  while (!worklist.empty()) {
    auto [oldTbl, newTbl] = std::move(worklist.back());
    worklist.pop_back();
    const void* oldPtr = oldTbl.pointer();
    if (oldPtr == nullptr || oldPtr == newTbl.pointer() || !visited.insert(oldPtr).second) {
      continue;
    }
    for (const auto& [k, v] : newTbl) {
      const sol::object prev = oldTbl.raw_get<sol::object>(k);
      if (v.get_type() == sol::type::table && prev.get_type() == sol::type::table) {
        worklist.emplace_back(prev.as<sol::table>(), v.as<sol::table>());
      } else if (v.get_type() == sol::type::function || prev == sol::lua_nil || prev.get_type() != sol::type::table) {
        oldTbl.raw_set(k, v);
      }
    }
  }
}

void ReconcileGlobalAliases(const sol::state_view& luaView, sol::table& oldTbl,
                            const std::vector<std::string>& globalKeys) {
  sol::table globals = luaView.globals();
  for (const auto& gk : globalKeys) {
    const sol::object cur = globals.raw_get<sol::object>(gk);
    if (cur.get_type() == sol::type::table && cur.pointer() != oldTbl.pointer()) {
      MergeTableInPlace(oldTbl, cur.as<sol::table>());
      globals.raw_set(gk, oldTbl);
    }
  }
}

std::vector<std::string> SnapshotGlobalAliases(const sol::state_view& luaView, const void* tablePtr) {
  std::vector<std::string> out;
  if (tablePtr == nullptr) return out;
  for (const auto& [k, v] : luaView.globals()) {
    if (k.get_type() == sol::type::string && v.get_type() == sol::type::table && v.pointer() == tablePtr) {
      out.push_back(k.as<std::string>());
    }
  }
  return out;
}
sol::table FindCachedModuleTable(const sol::table& cache, const std::vector<std::string>& matchedKeys) {
  for (const auto& keyStr : matchedKeys) {
    const sol::object cached = cache.raw_get<sol::object>(keyStr);
    if (cached.get_type() == sol::type::table) {
      return cached.as<sol::table>();
    }
  }
  return sol::lua_nil;
}

void ApplyReloadedModuleResult(const sol::state_view& luaView, sol::table& cache,
                               const std::vector<std::string>& matchedKeys, sol::table& oldTbl,
                               const std::vector<std::string>& globalKeys, const sol::object& returned) {
  if (oldTbl.valid()) {
    if (returned.get_type() == sol::type::table) {
      MergeTableInPlace(oldTbl, returned.as<sol::table>());
    }
    ReconcileGlobalAliases(luaView, oldTbl, globalKeys);
    if (cache.valid()) {
      for (const auto& keyStr : matchedKeys) {
        cache.raw_set(keyStr, oldTbl);
      }
    }
    return;
  }
  if (!cache.valid()) return;
  const sol::object stored =
      (!returned.valid() || returned == sol::lua_nil) ? sol::make_object(luaView, true) : returned;
  for (const auto& keyStr : matchedKeys) {
    cache.raw_set(keyStr, stored);
  }
}
}  // namespace

namespace octarine {

void LuaScriptHotReloadTracker::EvictImportCacheForPath(const sol::state_view& luaView,
                                                        const std::string& changedPath) {
  const sol::object cacheObj = luaView.registry().get<sol::object>(kImportCacheKey);
  if (!cacheObj.is<sol::table>()) return;
  sol::table cache = cacheObj.as<sol::table>();
  for (const auto& keyStr : FindMatchingImportCacheKeys(cache, changedPath)) {
    cache.raw_set(keyStr, sol::lua_nil);
  }
}

bool LuaScriptHotReloadTracker::ReloadModule(const sol::state_view& luaView, const std::string& absPath) {
  if (absPath.empty()) return false;
  const sol::object dofileObj = luaView.globals().raw_get<sol::object>("dofile");
  if (!dofileObj.is<sol::protected_function>()) {
    Logger::ErrorLua("Hot reload failed for '" + absPath + "': dofile not installed");
    return false;
  }

  sol::table cache;
  std::vector<std::string> matchedKeys;
  sol::table oldTbl;
  if (const sol::object cacheObj = luaView.registry().get<sol::object>(kImportCacheKey); cacheObj.is<sol::table>()) {
    cache = cacheObj.as<sol::table>();
    matchedKeys = FindMatchingImportCacheKeys(cache, absPath);
    oldTbl = FindCachedModuleTable(cache, matchedKeys);
  }

  const auto globalKeys =
      oldTbl.valid() ? SnapshotGlobalAliases(luaView, oldTbl.pointer()) : std::vector<std::string>{};
  auto dofileFn = dofileObj.as<sol::protected_function>();
  const sol::protected_function_result result = dofileFn(absPath);
  if (!result.valid()) {
    const sol::error err = result;
    Logger::ErrorLua("Hot reload failed for '" + absPath + "': " + err.what());
    return false;
  }

  ApplyReloadedModuleResult(luaView, cache, matchedKeys, oldTbl, globalKeys, result.get<sol::object>());
  Logger::Info("Hot reload module: " + absPath);
  return true;
}

std::vector<std::string> LuaScriptHotReloadTracker::Poll(const sol::state_view& luaView, const float dt,
                                                         const float pollInterval) {
  manualPollActive = true;
  if (watcher.Empty()) return {};
  if (dt > 0.0F) {
    accum += dt;
    if (accum < pollInterval) return {};
    accum = 0.0F;
  } else {
    accum = 0.0F;
  }
  auto changed = watcher.Poll();
  for (const auto& path : changed) {
    EvictImportCacheForPath(luaView, path);
  }
  return changed;
}

void LuaScriptHotReloadTracker::Tick(const sol::state_view& luaView, const float dt, const float pollInterval) {
  if (manualPollActive || watcher.Empty()) return;
  accum += dt;
  if (accum < pollInterval) return;
  accum = 0.0F;
  for (const auto& dirty : watcher.Poll()) {
    NotifyFileChanged(luaView, dirty);
  }
}

void LuaScriptHotReloadTracker::NotifyFileChanged(const sol::state_view& luaView, const std::string& absPath) const {
  if (absPath.empty()) return;
  if (const sol::protected_function cb = onReloadCallback; cb.valid()) {
    const sol::protected_function_result res = cb(absPath);
    if (!res.valid()) {
      const sol::error err = res;
      Logger::ErrorLua("Hot reload on_reload callback failed for '" + absPath + "': " + err.what());
      return;
    }
    const sol::object ret = res.get<sol::object>();
    if (ret.is<bool>() && ret.as<bool>()) {
      EvictImportCacheForPath(luaView, absPath);
      return;
    }
  }
  static_cast<void>(ReloadModule(luaView, absPath));
}

}  // namespace octarine

void ScriptHotReload::Tick(Registry& registry, sol::state& lua, float dt, float pollSeconds) {
  accumulator_ += dt;
  if (accumulator_ < pollSeconds) {
    return;
  }
  accumulator_ = 0.0F;

  RefreshTracking(registry);
  if (watcher_.Empty()) {
    return;
  }
  for (const auto& dirty : watcher_.Poll()) {
    ReloadFile(dirty, registry, lua);
  }
}

const std::string& ScriptHotReload::ResolveCanonical(const std::string& rawPath) {
  if (const auto it = raw_to_canonical_.find(rawPath); it != raw_to_canonical_.end()) {
    return it->second;
  }
  return raw_to_canonical_.emplace(rawPath, Canonicalize(rawPath)).first->second;
}

void ScriptHotReload::ForceReloadAll(Registry& registry, sol::state& lua) {
  std::unordered_set<std::string> paths;
  auto query = registry.CreateQuery<ScriptComponent>();
  query->ForEach([&](const ScriptComponent& sc) {
    if (!sc.sourcePath.empty()) {
      paths.insert(ResolveCanonical(sc.sourcePath));
    }
  });
  for (const auto& p : paths) {
    ReloadFile(p, registry, lua);
  }
}

void ScriptHotReload::RefreshTracking(Registry& registry) {
  std::unordered_set<std::string> seen;
  auto query = registry.CreateQuery<ScriptComponent>();
  query->ForEach([&](const ScriptComponent& sc) {
    if (!sc.sourcePath.empty()) {
      seen.insert(ResolveCanonical(sc.sourcePath));
    }
  });

  for (const auto& path : seen) {
    if (tracked_.find(path) == tracked_.end()) {
      watcher_.Track(path);
      tracked_.insert(path);
    }
  }
  for (auto it = tracked_.begin(); it != tracked_.end();) {
    if (seen.find(*it) == seen.end()) {
      watcher_.Untrack(*it);
      it = tracked_.erase(it);
    } else {
      ++it;
    }
  }
}

void ScriptHotReload::ReloadFile(const std::string& canonicalPath, Registry& registry, sol::state& lua) {
  // protected_function (not plain sol::function) so Lua errors return invalid results instead of
  // propagating as C++ exceptions — engine + tests compile without /EHsc. Explicit .get<>()
  // dodges GCC -Wconversion ambiguity between operator T() and the ctor overload.
  auto dofile = lua["dofile"].get<sol::protected_function>();
  if (!dofile.valid()) {
    RecordFailure(canonicalPath, "dofile not installed");
    return;
  }

  sol::protected_function_result result = dofile(canonicalPath);
  if (!result.valid()) {
    const auto err = result.get<sol::error>();
    RecordFailure(canonicalPath, err.what());
    return;
  }

  const auto returned = result.get<sol::object>();
  if (!returned.is<sol::table>()) {
    RecordFailure(canonicalPath, "script did not return a table");
    return;
  }
  const sol::table newTable = returned.as<sol::table>();

  int swapped = 0;
  auto query = registry.CreateQuery<ScriptComponent>();
  query->ForEach([&](ScriptComponent& sc) {
    if (!sc.sourcePath.empty() && ResolveCanonical(sc.sourcePath) == canonicalPath) {
      if (SwapComponent(sc, newTable)) {
        ++swapped;
      }
    }
  });
  RecordSuccess(canonicalPath);
  Logger::Info("Hot reload: " + canonicalPath + " (" + std::to_string(swapped) + " entities)");
}

bool ScriptHotReload::SwapComponent(ScriptComponent& sc, const sol::table& newTable) {
  using namespace LuaComponentHelpers;
  // Preserve per-entity state (`data` sub-table) across the swap. Authors mutate this at
  // runtime; clobbering it would defeat the point of hot reload.
  const auto preservedData = sc.script_table.valid() ? sc.script_table.get<sol::object>("data") : sol::object();

  // Resolve new callbacks first so we never end up with a half-swapped state if Lua throws.
  sol::protected_function newUpdate = SafeGetProtectedFunction(newTable, "on_update");
  sol::protected_function newDebugGui = SafeGetProtectedFunction(newTable, "on_debug_gui");
  sol::protected_function newOnCollision = SafeGetProtectedFunction(newTable, "on_collision");
  sol::protected_function newOnCollisionExit = SafeGetProtectedFunction(newTable, "on_collision_exit");
  sol::protected_function newOnDestroy = SafeGetProtectedFunction(newTable, "on_destroy");

  // Drop old protected_function refs before assigning the new table - pins on the old chunk
  // would otherwise leak across reloads (sol2 holds Lua-side registry refs).
  sc.updateFunction = sol::lua_nil;
  sc.onDebugGUIFunction = sol::lua_nil;
  sc.onCollisionFunction = sol::lua_nil;
  sc.onCollisionExitFunction = sol::lua_nil;
  sc.onDestroyFunction = sol::lua_nil;
  sc.script_table = newTable;
  if (preservedData.valid() && preservedData.get_type() != sol::type::lua_nil) {
    sc.script_table["data"] = preservedData;
  }
  sc.updateFunction = newUpdate;
  sc.onDebugGUIFunction = newDebugGui;
  sc.onCollisionFunction = newOnCollision;
  sc.onCollisionExitFunction = newOnCollisionExit;
  sc.onDestroyFunction = newOnDestroy;
  return true;
}

void ScriptHotReload::RecordSuccess(const std::string& path) {
  last_.path = path;
  last_.error.clear();
  ++last_.totalReloads;
}

void ScriptHotReload::RecordFailure(const std::string& path, const std::string& error) {
  last_.path = path;
  last_.error = error;
  ++last_.totalFailures;
  Logger::ErrorLua("Hot reload failed for '" + path + "': " + error);
}

#endif  // OCTARINE_SHIPPED
