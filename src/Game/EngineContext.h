#pragma once

// Centralized non-owning bundle of engine-level resources (SDL handles, EventBus,
// AssetManager, GameConfig) accessible to systems and Lua modules as a single typed singleton.
//
// Resource lifetimes are owned by Game (SDL handles), AudioSystem (mixer), and
// Registry singletons (AssetManager and GameConfig). EngineContext holds non-owning pointers.
//
// Forward declarations keep this header free of SDL and SDL_mixer includes.

struct SDL_Renderer;
struct SDL_Window;
struct MIX_Mixer;

class AssetManager;
class EventBus;
class GameConfig;
class MaterialRegistry;
struct PerformanceStats;
namespace octarine {
class SaveStore;
struct UserSettings;
}  // namespace octarine

struct RenderTimingSnapshot {
  double sortMs = 0.0;
  double drawMs = 0.0;
  double totalMs = 0.0;

  void Reset() noexcept {
    sortMs = 0.0;
    drawMs = 0.0;
    totalMs = 0.0;
  }
};

struct EngineContext {
  SDL_Renderer* sdlRenderer = nullptr;
  SDL_Window* sdlWindow = nullptr;
  MIX_Mixer* mixer = nullptr;
  EventBus* eventBus = nullptr;
  AssetManager* assets = nullptr;
  MaterialRegistry* materials = nullptr;
  GameConfig* config = nullptr;
  octarine::UserSettings* userSettings = nullptr;
  octarine::SaveStore* saveStore = nullptr;
  const PerformanceStats* perfStats = nullptr;
  RenderTimingSnapshot renderTiming{};
  float sceneRenderScale = 1.0F;
  float sceneRenderScaleX = 1.0F;
  float sceneRenderScaleY = 1.0F;
};
