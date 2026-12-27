#pragma once

#include <cstdint>
#include <sol/sol.hpp>
#include <string>
#include <vector>

class Registry;
struct SDL_Renderer;

// Per-phase high-resolution wall-clock breakdown captured on every SceneLoader::LoadScene call.
struct SceneLoadProfile {
  std::string scenePath;
  double totalMs{0.0};
  double manifestMs{0.0};
  double scriptMs{0.0};
  double textureMs{0.0};
  double audioMs{0.0};
  double tilemapMs{0.0};
  std::uint64_t entityCount{0};
};

// Manages the scene lifecycle: parsing scene scripts (table, function, and side-effect forms),
// acquire-before-release lifecycle for scene assets, entity loading, and scene swapping.
//
// Exposed to scripts via LuaBindingContext and the scene.* Lua module.
class SceneLoader {
 public:
  SceneLoader(Registry* registry, sol::state& lua) : registry_(registry), lua_(lua) {}

  SceneLoader(const SceneLoader&) = delete;
  SceneLoader& operator=(const SceneLoader&) = delete;
  SceneLoader(SceneLoader&&) = delete;
  SceneLoader& operator=(SceneLoader&&) = delete;

  ~SceneLoader() = default;

  // Request a scene swap. Once the frame loop is running (its first FlushPendingSceneLoad arms
  // deferral), this only records the path; the actual swap runs at the next FlushPendingSceneLoad()
  // - i.e. the top of FrameLoop::Update, outside any event dispatch / system ForEach. That deferral
  // is what makes it safe for a UIButton on_click handler to navigate: doing the swap inline would
  // clear + recreate entities in the same archetype chunk UIButtonSystem is mid-iteration over,
  // re-firing the click on a freshly created (and not-yet-transformed, so positioned at the origin)
  // button. Before deferral is armed (bake + the initial startup load) the swap happens immediately.
  // This is the entry the Lua `load_scene` global drives through.
  void RequestLoadScene(const std::string& scenePath);

  // Immediate, unconditional scene swap. RequestLoadScene/FlushPendingSceneLoad call this; external
  // callers should prefer RequestLoadScene so in-frame navigation defers safely.
  void LoadScene(const std::string& scenePath);
  void ReloadScene();
  void StopScene();

  // Arm deferral (first call) and perform a pending deferred swap or stop, if any. Called at the top
  // of the frame, before systems run, so the new scene's entities get their GlobalTransformComponent
  // populated this same frame. Never reached under bake (no frame loop), so bake loads stay immediate.
  void FlushPendingSceneLoad();

  // Record asset ids acquired for the current scene so StopScene/the next LoadScene releases
  // them. Deduped against ids already tracked. Called by the C++ scene loader and by the
  // `acquire_scene_assets` Lua global (which serves scenes that load via a side-effect script
  // rather than returning a table). Safe to call repeatedly with overlapping sets.
  void TrackSceneAssets(const std::vector<std::string>& assetIds);

  // True between a successful LoadScene/ReloadScene and the next StopScene.
  [[nodiscard]] bool IsSceneRunning() const { return scene_running_; }
  [[nodiscard]] bool LastLoadFailed() const { return last_load_failed_; }
  [[nodiscard]] const std::string& GetCurrentScenePath() const { return current_scene_path_; }
  [[nodiscard]] const SceneLoadProfile& GetLastLoadProfile() const { return last_load_profile_; }

 private:
  // Clear the current scene's user entities and reset per-scene Lua input state, without
  // touching acquired assets. Asset release is sequenced separately so a scene swap can acquire
  // the next scene's set before releasing the previous one (acquire-before-release).
  void clearSceneEntities();
  void stopSceneImmediate();
  void loadSceneTableAssets(const sol::table& sceneTable, SDL_Renderer* renderer, SceneLoadProfile& profile);
  bool acquireSceneTableRefs(const sol::table& sceneTable, const std::string& fullPath, SDL_Renderer* renderer,
                             SceneLoadProfile& profile);
  bool executeSceneTable(const sol::table& sceneTable, const std::string& fullPath, SDL_Renderer* renderer,
                         SceneLoadProfile& profile, const std::vector<std::string>& previousSceneAssets);

  Registry* registry_;
  sol::state& lua_;
  bool loading_scene_ = false;
  bool scene_running_ = false;
  bool last_load_failed_ = false;
  // Deferred-swap state. deferred_swaps_ flips on once the live loop is running; while set,
  // RequestLoadScene and StopScene only stash pending state (last request wins) and
  // FlushPendingSceneLoad does the work.
  bool deferred_swaps_ = false;
  bool has_pending_scene_ = false;
  bool has_pending_stop_ = false;
  std::string pending_scene_path_;
  // Asset ids acquired for the currently loaded scene. StopScene releases these; LoadScene
  // acquires the next scene's set first (acquire-before-release) so shared assets never churn.
  std::vector<std::string> current_scene_assets_;
  std::string current_scene_path_;
  SceneLoadProfile last_load_profile_;
};
