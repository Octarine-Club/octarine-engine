#pragma once

#include <memory>
#include <sol/forward.hpp>

#include "ECS/System.h"

class EventBus;
class GameConfig;
class Registry;
class Renderer;
class LuaBindingContext;
namespace octarine {
struct UserSettings;
}  // namespace octarine

namespace game_module {

void RegisterComponentBindings();
void InstallSingletons(Registry& registry);
void RegisterSimulationSystems(Registry& registry, const std::unique_ptr<EventBus>& eventBus,
                               SystemId velocityIntegration);
void RegisterEventSystems(Registry& registry, const std::unique_ptr<EventBus>& eventBus);
void InstallLuaFunctions(sol::state& lua, LuaBindingContext& ctx);
void RegisterDebugUI(Registry& registry);

// Optional post-scene/custom render pass registration hook using an explicit callback so native
// game modules that do not register custom passes continue linking cleanly on every toolchain
// (including MSVC, which lacks weak function symbols).
using RenderPassHookFn = void (*)(Registry&, Renderer&);

inline RenderPassHookFn& RenderPassHookStorage() noexcept {
  static RenderPassHookFn fn = nullptr;
  return fn;
}

inline void SetRenderPassHook(const RenderPassHookFn fn) noexcept { RenderPassHookStorage() = fn; }

inline void InvokeRegisterRenderPasses(Registry& registry, Renderer& renderer) {
  if (const RenderPassHookFn fn = RenderPassHookStorage(); fn != nullptr) {
    fn(registry, renderer);
  }
}

// Optional platform-agnostic lifecycle hooks using the same explicit callback storage pattern so
// downstream game modules that do not register them continue linking cleanly on every toolchain.
using PreInitHookFn = bool (*)(bool headless, bool bakeMode);
using PreWindowCreateHookFn = void (*)(Registry&, GameConfig&, octarine::UserSettings&);
using FrameTickHookFn = void (*)(Registry&, float realDt);
using SceneUnloadHookFn = void (*)(Registry&);
using ShutdownHookFn = void (*)();

inline PreInitHookFn& PreInitHookStorage() noexcept {
  static PreInitHookFn fn = nullptr;
  return fn;
}

inline void SetPreInitHook(const PreInitHookFn fn) noexcept { PreInitHookStorage() = fn; }

[[nodiscard]] inline bool InvokeOnPreInit(const bool headless, const bool bakeMode) {
  if (const PreInitHookFn fn = PreInitHookStorage(); fn != nullptr) {
    return fn(headless, bakeMode);
  }
  return true;
}

inline PreWindowCreateHookFn& PreWindowCreateHookStorage() noexcept {
  static PreWindowCreateHookFn fn = nullptr;
  return fn;
}

inline void SetPreWindowCreateHook(const PreWindowCreateHookFn fn) noexcept { PreWindowCreateHookStorage() = fn; }

inline void InvokeOnPreWindowCreate(Registry& registry, GameConfig& config, octarine::UserSettings& settings) {
  if (const PreWindowCreateHookFn fn = PreWindowCreateHookStorage(); fn != nullptr) {
    fn(registry, config, settings);
  }
}

inline FrameTickHookFn& FrameTickHookStorage() noexcept {
  static FrameTickHookFn fn = nullptr;
  return fn;
}

inline void SetFrameTickHook(const FrameTickHookFn fn) noexcept { FrameTickHookStorage() = fn; }

inline void InvokeOnFrameTick(Registry& registry, const float realDt) {
  if (const FrameTickHookFn fn = FrameTickHookStorage(); fn != nullptr) {
    fn(registry, realDt);
  }
}

inline SceneUnloadHookFn& SceneUnloadHookStorage() noexcept {
  static SceneUnloadHookFn fn = nullptr;
  return fn;
}

inline void SetSceneUnloadHook(const SceneUnloadHookFn fn) noexcept { SceneUnloadHookStorage() = fn; }

inline void InvokeOnSceneUnload(Registry& registry) {
  if (const SceneUnloadHookFn fn = SceneUnloadHookStorage(); fn != nullptr) {
    fn(registry);
  }
}

inline ShutdownHookFn& ShutdownHookStorage() noexcept {
  static ShutdownHookFn fn = nullptr;
  return fn;
}

inline void SetShutdownHook(const ShutdownHookFn fn) noexcept { ShutdownHookStorage() = fn; }

inline void InvokeOnShutdown() {
  if (const ShutdownHookFn fn = ShutdownHookStorage(); fn != nullptr) {
    fn();
  }
}

}  // namespace game_module
