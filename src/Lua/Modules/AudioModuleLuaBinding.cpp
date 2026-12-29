#include "Lua/Modules/AudioModuleLuaBinding.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "Audio/AudioGainRegistry.h"
#include "ECS/Registry.h"
#include "EventBus/EventBus.h"
#include "Events/AudioPlayEvent.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "General/Logger.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/LuaSchemaRegistry.h"
#include "Systems/AudioSystem.h"

namespace {
using octarine::lua_schema::LuaSchemaRegistry;

EventBus* TryGetEventBus(LuaBindingContext& ctx) {
  if (const Registry* registry = ctx.GetRegistry()) {
    if (const auto* ectx = registry->TryGet<EngineContext>()) {
      return ectx->eventBus;
    }
  }
  return nullptr;
}

AudioSystem* TryGetAudioSystem(LuaBindingContext& ctx) {
  if (Registry* registry = ctx.GetRegistry()) {
    if (auto* audioSysPtr = registry->TryGet<AudioSystem*>()) {
      return *audioSysPtr;
    }
  }
  return nullptr;
}

octarine::AudioGainRegistry* EnsureAudioGainRegistry(LuaBindingContext& ctx) {
  auto* registry = ctx.GetRegistry();
  if (registry == nullptr) return nullptr;
  if (auto* gainReg = registry->TryGet<octarine::AudioGainRegistry>()) {
    return gainReg;
  }
  auto& gainReg = registry->Set<octarine::AudioGainRegistry>(octarine::AudioGainRegistry{});
  if (auto* eventBus = TryGetEventBus(ctx)) {
    gainReg.Subscribe(*eventBus);
  }
  return &gainReg;
}

void PlaySound(LuaBindingContext& ctx, const std::string& clipId, const sol::optional<float> volume,
               const sol::optional<float> pitch, const sol::optional<std::string>& bus) {
  auto* eventBus = TryGetEventBus(ctx);
  if (!eventBus) {
    Logger::Error("play_sound called before event bus is ready");
    return;
  }
  eventBus->EmitEvent<AudioPlayEvent>(clipId, volume.value_or(1.0F), true, pitch.value_or(1.0F),
                                      bus.value_or(std::string{}));
}

void SetAudioCueGain(LuaBindingContext& ctx, const std::string& clipId, const float gain) {
  if (clipId.empty()) return;
  if (auto* gainReg = EnsureAudioGainRegistry(ctx)) {
    gainReg->cue_gains[clipId] = std::clamp(gain, 0.0F, 1.0F);
  }
}

void SetNativeSfxVolume(LuaBindingContext& ctx, const float sfxVolume, const sol::optional<bool> muted) {
  auto* gainReg = EnsureAudioGainRegistry(ctx);
  if (gainReg == nullptr) return;
  gainReg->sfx_volume = std::clamp(sfxVolume, 0.0F, 1.0F);
  if (muted.has_value()) {
    gainReg->muted = *muted;
  }
}

void SetAudioClipLimits(LuaBindingContext& ctx, const std::string& clipId, const int maxVoices,
                        const sol::optional<float> minIntervalSec) {
  if (clipId.empty()) return;
  auto* gainReg = EnsureAudioGainRegistry(ctx);
  if (gainReg == nullptr) return;
  const int clampedVoices = std::max(0, maxVoices);
  const float clampedInterval = std::max(0.0F, minIntervalSec.value_or(0.0F));
  if (clipId == "*") {
    gainReg->default_max_voices = clampedVoices;
    gainReg->default_min_interval_sec = clampedInterval;
  } else {
    gainReg->clip_limits[clipId] = octarine::AudioClipLimit{clampedVoices, clampedInterval};
  }
}

AudioStemPlayOptions ParseStemOptions(const sol::optional<sol::table>& optsTable) {
  AudioStemPlayOptions opts{};
  if (!optsTable.has_value()) return opts;
  const sol::table& t = *optsTable;
  if (const sol::optional<std::string> busName = t["bus"]; busName) {
    if (const auto parsed = AudioSystem::ParseBusName(*busName)) {
      opts.bus = *parsed;
    }
  }
  if (const sol::optional<bool> loop = t["loop"]; loop) {
    opts.defaultLoop = *loop;
  }
  if (const sol::optional<float> fadeIn = t["fade_in"]; fadeIn) {
    opts.fadeInSec = *fadeIn;
  } else if (const sol::optional<float> fadeInCamel = t["fadeIn"]; fadeInCamel) {
    opts.fadeInSec = *fadeInCamel;
  }
  return opts;
}

std::vector<AudioStemSpec> ParseStemSpecs(const sol::table& stemsTable, const bool defaultLoop) {
  std::vector<AudioStemSpec> specs;
  for (const auto& [key, val] : stemsTable) {
    if (!val.is<sol::table>()) continue;
    const sol::table entry = val.as<sol::table>();
    AudioStemSpec spec{};
    if (const sol::optional<std::string> asset = entry["asset"]; asset) {
      spec.asset = *asset;
    } else if (const sol::optional<std::string> clip = entry["clip"]; clip) {
      spec.asset = *clip;
    }
    if (spec.asset.empty()) continue;

    if (const sol::optional<std::string> name = entry["name"]; name) {
      spec.name = *name;
    } else if (key.is<std::string>()) {
      spec.name = key.as<std::string>();
    } else {
      spec.name = spec.asset;
    }
    spec.gain = entry["gain"].get_or(1.0F);
    spec.loop = entry["loop"].get_or(defaultLoop);
    specs.push_back(std::move(spec));
  }
  return specs;
}

template <typename Fn>
void WithAudioBus(LuaBindingContext& ctx, const std::string& bus, Fn&& fn, const char* warnCaller = nullptr) {
  const auto parsed = AudioSystem::ParseBusName(bus);
  if (!parsed) {
    if (warnCaller != nullptr) {
      Logger::Warn(std::string(warnCaller) + ": unknown bus '" + bus + "'");
    }
    return;
  }
  if (auto* audioSys = TryGetAudioSystem(ctx)) {
    std::forward<Fn>(fn)(*audioSys, *parsed);
  }
}

void BindBusControlFunctions(sol::table& audioTable, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(audioTable, "audio", "set_bus_volume",
                                 [&ctx](const std::string& bus, const float gain) {
                                   WithAudioBus(
                                       ctx, bus,
                                       [gain](AudioSystem& sys, const AudioBus b) { sys.SetBusVolume(b, gain); },
                                       "audio.set_bus_volume");
                                 },
                                 {"bus", "gain"});

  LuaSchemaRegistry::SetFunction(
      audioTable, "audio", "get_bus_volume",
      [&ctx](const std::string& bus) -> float {
        float vol = 1.0F;
        WithAudioBus(ctx, bus, [&vol](AudioSystem& sys, const AudioBus b) { vol = sys.GetBusVolume(b); });
        return vol;
      },
      {"bus"});

  LuaSchemaRegistry::SetFunction(audioTable, "audio", "fade_bus",
                                 [&ctx](const std::string& bus, const float targetGain, const float durationSec) {
                                   WithAudioBus(ctx, bus,
                                                [targetGain, durationSec](AudioSystem& sys, const AudioBus b) {
                                                  sys.FadeBus(b, targetGain, durationSec);
                                                });
                                 },
                                 {"bus", "targetGain", "durationSec"});

  LuaSchemaRegistry::SetFunction(audioTable, "audio", "pause_bus",
                                 [&ctx](const std::string& bus) {
                                   WithAudioBus(ctx, bus, [](AudioSystem& sys, const AudioBus b) { sys.PauseBus(b); });
                                 },
                                 {"bus"});

  LuaSchemaRegistry::SetFunction(audioTable, "audio", "resume_bus",
                                 [&ctx](const std::string& bus) {
                                   WithAudioBus(ctx, bus, [](AudioSystem& sys, const AudioBus b) { sys.ResumeBus(b); });
                                 },
                                 {"bus"});

  LuaSchemaRegistry::SetFunction(audioTable, "audio", "stop_bus",
                                 [&ctx](const std::string& bus) {
                                   WithAudioBus(ctx, bus, [](AudioSystem& sys, const AudioBus b) { sys.StopBus(b); });
                                 },
                                 {"bus"});

  LuaSchemaRegistry::SetFunction(
      audioTable, "audio", "duck_bus",
      [&ctx](const std::string& bus, const float targetGain, const sol::optional<float> attackSec,
             const sol::optional<float> holdSec, const sol::optional<float> releaseSec) {
        WithAudioBus(ctx, bus, [targetGain, attackSec, holdSec, releaseSec](AudioSystem& sys, const AudioBus b) {
          sys.DuckBus(b, targetGain, attackSec.value_or(0.05F), holdSec.value_or(0.2F), releaseSec.value_or(0.25F));
        });
      },
      {"bus", "targetGain", "attackSec", "holdSec", "releaseSec"});
}

void SetMasterVolumeState(LuaBindingContext& ctx, const float volume) {
  const float clamped = std::clamp(volume, 0.0F, 1.0F);
  auto* registry = ctx.GetRegistry();
  if (registry == nullptr) return;
  if (auto* config = registry->TryGet<GameConfig>()) {
    config->GetEngineOptions().masterVolume = clamped;
  }
  if (const auto* ectx = registry->TryGet<EngineContext>(); ectx != nullptr && ectx->mixer != nullptr) {
    MIX_SetMixerGain(ectx->mixer, clamped);
  }
}

void SetSfxVolumeState(LuaBindingContext& ctx, const float volume, const sol::optional<bool> muted) {
  const float clamped = std::clamp(volume, 0.0F, 1.0F);
  if (auto* audioSys = TryGetAudioSystem(ctx)) {
    audioSys->SetBusVolume(AudioBus::Sfx, clamped);
    // Keep AudioGainRegistry::sfx_volume at unity so the SFX bus is the
    // single gain stage (avoiding squaring SFX volume).
    SetNativeSfxVolume(ctx, 1.0F, muted);
  } else {
    SetNativeSfxVolume(ctx, clamped, muted);
  }
}

void BindStemAndCompatFunctions(sol::table& audioTable, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(
      audioTable, "audio", "play",
      [&ctx](const std::string& clipId, const sol::optional<float> volume, const sol::optional<float> pitch,
             const sol::optional<std::string>& bus) { PlaySound(ctx, clipId, volume, pitch, bus); },
      {"clipId", "volume", "pitch", "bus"});

  LuaSchemaRegistry::SetFunction(audioTable, "audio", "set_master_volume",
                                 [&ctx](const float volume) { SetMasterVolumeState(ctx, volume); }, {"volume"});

  LuaSchemaRegistry::SetFunction(
      audioTable, "audio", "set_sfx_volume",
      [&ctx](const float volume, const sol::optional<bool> muted) { SetSfxVolumeState(ctx, volume, muted); },
      {"volume", "muted"});

  LuaSchemaRegistry::SetFunction(audioTable, "audio", "play_stems",
                                 [&ctx](const std::string& groupName, const sol::table& stemsTable,
                                        const sol::optional<sol::table>& optsTable) -> bool {
                                   auto* audioSys = TryGetAudioSystem(ctx);
                                   if (audioSys == nullptr) return false;
                                   const AudioStemPlayOptions opts = ParseStemOptions(optsTable);
                                   const auto specs = ParseStemSpecs(stemsTable, opts.defaultLoop);
                                   return audioSys->PlayStems(groupName, specs, opts);
                                 },
                                 {"groupName", "stemsTable", "opts"});

  LuaSchemaRegistry::SetFunction(audioTable, "audio", "set_stem_gain",
                                 [&ctx](const std::string& groupName, const std::string& stemName,
                                        const float targetGain, const sol::optional<float> fadeSec) -> bool {
                                   auto* audioSys = TryGetAudioSystem(ctx);
                                   if (audioSys == nullptr) return false;
                                   return audioSys->SetStemGain(groupName, stemName, targetGain,
                                                                fadeSec.value_or(0.0F));
                                 },
                                 {"groupName", "stemName", "targetGain", "fadeSec"});

  LuaSchemaRegistry::SetFunction(audioTable, "audio", "stop_stems",
                                 [&ctx](const std::string& groupName, const sol::optional<float> fadeSec) {
                                   if (auto* audioSys = TryGetAudioSystem(ctx)) {
                                     audioSys->StopStems(groupName, fadeSec.value_or(0.0F));
                                   }
                                 },
                                 {"groupName", "fadeSec"});

  LuaSchemaRegistry::SetFunction(
      audioTable, "audio", "set_cue_gain",
      [&ctx](const std::string& clipId, const float gain) { SetAudioCueGain(ctx, clipId, gain); }, {"clipId", "gain"});

  LuaSchemaRegistry::SetFunction(
      audioTable, "audio", "set_clip_limits",
      [&ctx](const std::string& clipId, const int maxVoices, const sol::optional<float> minIntervalSec) {
        SetAudioClipLimits(ctx, clipId, maxVoices, minIntervalSec);
      },
      {"clipId", "maxVoices", "minIntervalSec"});
}

}  // namespace

void LuaModuleBinding<AudioModule>::install(sol::state& lua, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(
      lua, "play_sound",
      [&ctx](const std::string& clipId, const sol::optional<float> volume, const sol::optional<float> pitch,
             const sol::optional<std::string>& bus) { PlaySound(ctx, clipId, volume, pitch, bus); });

  LuaSchemaRegistry::SetFunction(lua, "set_audio_cue_gain", [&ctx](const std::string& clipId, const float gain) {
    SetAudioCueGain(ctx, clipId, gain);
  });

  LuaSchemaRegistry::SetFunction(
      lua, "set_native_sfx_volume",
      [&ctx](const float sfxVolume, const sol::optional<bool> muted) { SetNativeSfxVolume(ctx, sfxVolume, muted); });

  LuaSchemaRegistry::SetFunction(
      lua, "set_audio_clip_limits",
      [&ctx](const std::string& clipId, const int maxVoices, const sol::optional<float> minIntervalSec) {
        SetAudioClipLimits(ctx, clipId, maxVoices, minIntervalSec);
      });

  sol::table audioTable = lua.create_table();
  BindBusControlFunctions(audioTable, ctx);
  BindStemAndCompatFunctions(audioTable, ctx);
  lua["audio"] = audioTable;
}
