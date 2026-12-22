#pragma once

#include <sol/sol.hpp>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "General/FileWatcher.h"

class Registry;
struct ScriptComponent;

namespace octarine {
// Script-driven hot-reload tracker wrapping FileWatcher for Lua hot_reload.* bindings.
// Lifecycle: app/boot-scoped (survives SceneLoader::clearSceneEntities() so boot-installed
// watches and onReloadCallback stay active across scene swaps; cleared in ReleaseRegistryLuaOwnedState).
struct LuaScriptHotReloadTracker {
  FileWatcher watcher{};
  float accum = 0.0F;
  sol::protected_function onReloadCallback{};
  // Set when Lua explicitly calls hot_reload.poll_scripts(); causes FrameLoop's Tick() to yield
  // so manual callers do not race with automatic polling on the shared FileWatcher.
  bool manualPollActive = false;

#ifndef OCTARINE_SHIPPED
  void SetOnReload(sol::protected_function cb) {
    onReloadCallback = std::move(cb);
    manualPollActive = false;
  }
  void ClearOnReload() { onReloadCallback = sol::lua_nil; }

  static void EvictImportCacheForPath(const sol::state_view& luaView, const std::string& changedPath);
  static bool ReloadModule(const sol::state_view& luaView, const std::string& absPath);

  std::vector<std::string> Poll(const sol::state_view& luaView, float dt, float pollInterval);
  void Tick(const sol::state_view& luaView, float dt, float pollInterval);
  void NotifyFileChanged(const sol::state_view& luaView, const std::string& absPath) const;
#else
  void SetOnReload(const sol::protected_function&) {}
  void ClearOnReload() {}
  static void EvictImportCacheForPath(const sol::state_view&, const std::string&) {}
  static bool ReloadModule(const sol::state_view&, const std::string&) { return false; }
  std::vector<std::string> Poll(const sol::state_view&, float, float) { return {}; }
  void Tick(const sol::state_view&, float, float) {}
  void NotifyFileChanged(const sol::state_view&, const std::string&) const {}
#endif
};
}  // namespace octarine

#ifndef OCTARINE_SHIPPED

// Owns the watcher + auto-discovers file-backed ScriptComponents via a Registry query each tick.
// One instance lives in the Registry singleton set; ticked from the main loop. Inline
// ScriptComponents (empty sourcePath) are ignored.
class ScriptHotReload {
 public:
  struct ReloadInfo {
    std::string path;   // empty until first reload
    std::string error;  // non-empty if last reload failed
    int totalReloads = 0;
    int totalFailures = 0;
  };

  ScriptHotReload() = default;

  // Called from main loop. dt is real time (not time-scaled) so paused debug sessions still
  // iterate. lua state must be the same one ScriptComponents bound their tables against.
  void Tick(Registry& registry, sol::state& lua, float dt, float pollSeconds);

  // Forced reload of every file-backed ScriptComponent, ignoring mtime.
  void ForceReloadAll(Registry& registry, sol::state& lua);

  [[nodiscard]] const ReloadInfo& LastReload() const { return last_; }

 private:
  void RefreshTracking(Registry& registry);
  const std::string& ResolveCanonical(const std::string& rawPath);
  void ReloadFile(const std::string& canonicalPath, Registry& registry, sol::state& lua);
  bool SwapComponent(ScriptComponent& sc, const sol::table& newTable);
  void RecordSuccess(const std::string& path);
  void RecordFailure(const std::string& path, const std::string& error);

  FileWatcher watcher_;
  std::unordered_set<std::string> tracked_;  // canonical paths the watcher currently watches
  std::unordered_map<std::string, std::string> raw_to_canonical_{};
  float accumulator_ = 0.0F;
  ReloadInfo last_;
};

#else

// Shipped stub.
class ScriptHotReload {
 public:
  struct ReloadInfo {};
  void Tick(Registry&, sol::state&, float, float) {}
  void ForceReloadAll(Registry&, sol::state&) {}
  [[nodiscard]] ReloadInfo LastReload() const { return {}; }
};

#endif
