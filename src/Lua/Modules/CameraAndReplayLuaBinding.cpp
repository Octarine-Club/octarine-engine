#include "Lua/Modules/CameraAndReplayLuaBinding.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>
#include <tuple>

#include "ECS/Registry.h"
#include "Game/GameConfig.h"
#include "General/FileSandbox.h"
#include "General/Logger.h"
#include "General/Utf8Path.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/LuaSafeNumbers.h"
#include "Lua/LuaSchemaRegistry.h"
#include "Systems/CameraFollowSystem.h"
#include "Systems/InputRecorder.h"
#include "Systems/InputSystem.h"

namespace {
using octarine::lua_schema::LuaSchemaRegistry;

const CameraShakeState* TryGetShakeState(LuaBindingContext& ctx) {
  const Registry* reg = ctx.GetRegistry();
  return reg != nullptr ? reg->TryGet<CameraShakeState>() : nullptr;
}

CameraShakeState* TryEnsureShakeState(LuaBindingContext& ctx) {
  Registry* reg = ctx.GetRegistry();
  return reg != nullptr ? &CameraShakeState::Ensure(*reg) : nullptr;
}

void ApplyShakeConfig(LuaBindingContext& ctx, const sol::table& opts) {
  auto* shake = TryEnsureShakeState(ctx);
  if (shake == nullptr) {
    return;
  }
  if (const auto v = opts.get<sol::optional<float>>("max_offset_px"); v.has_value()) {
    shake->maxOffsetPx = std::max(0.0f, *v);
  }
  if (const auto v = opts.get<sol::optional<float>>("max_rotation_rad"); v.has_value()) {
    shake->maxRotationRad = std::max(0.0f, *v);
  }
  if (const auto v = opts.get<sol::optional<float>>("trauma_decay"); v.has_value()) {
    shake->traumaDecay = std::max(0.0f, *v);
  }
  if (const auto v = opts.get<sol::optional<float>>("noise_frequency"); v.has_value()) {
    shake->noiseFrequency = std::max(0.0f, *v);
  }
}

void BindCameraMutators(sol::table& cam, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(cam, "camera", "add_trauma", [&ctx](const float amount) {
    if (auto* shake = TryEnsureShakeState(ctx)) {
      shake->AddTrauma(amount);
    }
  });

  LuaSchemaRegistry::SetFunction(cam, "camera", "add_kick",
                                 [&ctx](const float dx, const float dy, const sol::optional<float>& decayOpt) {
                                   if (auto* shake = TryEnsureShakeState(ctx)) {
                                     shake->AddKick(dx, dy, decayOpt.value_or(0.0f));
                                   }
                                 });

  LuaSchemaRegistry::SetFunction(cam, "camera", "set_shake_scale", [&ctx](const float scale) {
    if (auto* shake = TryEnsureShakeState(ctx)) {
      shake->SetShakeScale(scale);
    }
  });

  LuaSchemaRegistry::SetFunction(cam, "camera", "set_shake_config",
                                 [&ctx](const sol::table& opts) { ApplyShakeConfig(ctx, opts); });

  LuaSchemaRegistry::SetFunction(cam, "camera", "reset_shake", [&ctx]() {
    if (Registry* reg = ctx.GetRegistry()) {
      if (auto* shake = reg->TryGet<CameraShakeState>()) {
        shake->Reset();
      }
    }
  });
}

void BindCameraQueries(sol::table& cam, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(cam, "camera", "get_shake_scale", [&ctx]() -> float {
    const auto* shake = TryGetShakeState(ctx);
    return shake != nullptr ? shake->GetShakeScale() : 1.0f;
  });

  LuaSchemaRegistry::SetFunction(cam, "camera", "get_trauma", [&ctx]() -> float {
    const auto* shake = TryGetShakeState(ctx);
    return shake != nullptr ? shake->GetTrauma() : 0.0f;
  });

  LuaSchemaRegistry::SetFunction(cam, "camera", "get_offset", [&ctx]() -> std::tuple<float, float> {
    const auto* shake = TryGetShakeState(ctx);
    return shake != nullptr ? std::tuple<float, float>{shake->offsetX, shake->offsetY}
                            : std::tuple<float, float>{0.0f, 0.0f};
  });

  LuaSchemaRegistry::SetFunction(cam, "camera", "get_rotation", [&ctx]() -> float {
    const auto* shake = TryGetShakeState(ctx);
    return shake != nullptr ? shake->rotationRad : 0.0f;
  });
}

void BindCameraTable(sol::state& lua, LuaBindingContext& ctx) {
  sol::table cam = lua.create_table();
  BindCameraMutators(cam, ctx);
  BindCameraQueries(cam, ctx);
  lua["camera"] = cam;
}

InputRecorder* TryGetRecorder(LuaBindingContext& ctx) {
  Registry* reg = ctx.GetRegistry();
  return reg != nullptr ? reg->TryGet<InputRecorder>() : nullptr;
}

InputRecorder::ReplayMetadata ParseReplayMetadata(Registry* reg, const sol::optional<sol::table>& metaOpt) {
  InputRecorder::ReplayMetadata meta{};
  if (reg != nullptr) {
    if (const auto* cfg = reg->TryGet<GameConfig>()) {
      const float dt = cfg->GetEngineOptions().fixedStepDt;
      if (dt > 0.0f) {
        meta.fixedStepDt = dt;
      }
    }
  }
  if (metaOpt.has_value()) {
    const sol::table& t = *metaOpt;
    if (const auto s = octarine::lua_safe::ReadOptIntegral<std::uint32_t>(t, "seed"); s.has_value()) {
      meta.seed = *s;
    }
    if (const auto dt = t.get<sol::optional<float>>("fixed_step_dt"); dt.has_value() && *dt > 0.0f) {
      meta.fixedStepDt = *dt;
    }
    if (const auto scene = t.get<sol::optional<std::string>>("initial_scene"); scene.has_value()) {
      meta.initialScene = *scene;
    }
  }
  return meta;
}

std::string ResolveSandboxedReplayPath(LuaBindingContext& ctx, const std::string& relativePath) {
  const std::string saveDataPath = ctx.GetSaveDataPath();
  if (saveDataPath.empty() || relativePath.empty()) {
    return {};
  }
  const std::filesystem::path replayRoot = octarine::Utf8Path(saveDataPath) / "replays";
  std::error_code ec;
  std::filesystem::create_directories(replayRoot, ec);
  if (ec) {
    return {};
  }
  return file_sandbox::Resolve(octarine::PathToUtf8(replayRoot), relativePath);
}

bool StartReplayRecording(LuaBindingContext& ctx, const std::string& path,
                          const sol::optional<sol::table>& metadataOpt) {
  Registry* reg = ctx.GetRegistry();
  if (reg == nullptr) {
    return false;
  }
  const std::string resolved = ResolveSandboxedReplayPath(ctx, path);
  if (resolved.empty()) {
    Logger::Warn("replay.start_recording: rejected path outside save data replays sandbox: '" + path + "'");
    return false;
  }
  return InputRecorder::Ensure(*reg).StartRecording(resolved, ParseReplayMetadata(reg, metadataOpt));
}

bool StartReplayPlayback(LuaBindingContext& ctx, const std::string& path) {
  Registry* reg = ctx.GetRegistry();
  if (reg == nullptr) {
    return false;
  }
  const std::string resolved = ResolveSandboxedReplayPath(ctx, path);
  if (resolved.empty()) {
    Logger::Warn("replay.start_playback: rejected path outside save data replays sandbox: '" + path + "'");
    return false;
  }
  return InputRecorder::Ensure(*reg).StartPlayback(resolved);
}

void BindReplayTable(sol::state& lua, LuaBindingContext& ctx) {
  sol::table replay = lua.create_table();

  LuaSchemaRegistry::SetFunction(replay, "replay", "start_recording",
                                 [&ctx](const std::string& path, const sol::optional<sol::table>& metadataOpt) -> bool {
                                   return StartReplayRecording(ctx, path, metadataOpt);
                                 });

  LuaSchemaRegistry::SetFunction(replay, "replay", "stop_recording", [&ctx]() -> bool {
    auto* recorder = TryGetRecorder(ctx);
    return recorder != nullptr && recorder->StopRecording();
  });

  LuaSchemaRegistry::SetFunction(replay, "replay", "start_playback",
                                 [&ctx](const std::string& path) -> bool { return StartReplayPlayback(ctx, path); });

  LuaSchemaRegistry::SetFunction(replay, "replay", "stop_playback", [&ctx]() {
    if (Registry* reg = ctx.GetRegistry()) {
      if (auto* recorder = reg->TryGet<InputRecorder>()) {
        recorder->StopPlayback(reg->TryGet<InputSystem>());
      }
    }
  });

  LuaSchemaRegistry::SetFunction(replay, "replay", "is_recording", [&ctx]() -> bool {
    const auto* recorder = TryGetRecorder(ctx);
    return recorder != nullptr && recorder->IsRecording();
  });

  LuaSchemaRegistry::SetFunction(replay, "replay", "is_playing_back", [&ctx]() -> bool {
    const auto* recorder = TryGetRecorder(ctx);
    return recorder != nullptr && recorder->IsPlayingBack();
  });

  LuaSchemaRegistry::SetFunction(replay, "replay", "get_tick", [&ctx]() -> std::uint64_t {
    const auto* recorder = TryGetRecorder(ctx);
    return recorder != nullptr ? recorder->GetTick() : 0ull;
  });

  lua["replay"] = replay;
}

}  // namespace

void LuaModuleBinding<CameraAndReplayModule>::install(sol::state& lua, LuaBindingContext& ctx) {
  BindCameraTable(lua, ctx);
  BindReplayTable(lua, ctx);
}
