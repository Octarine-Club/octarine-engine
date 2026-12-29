#include "Systems/AudioSystem.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

#include "AssetManager/AssetManager.h"
#include "Audio/AudioGainRegistry.h"
#include "Components/AudioActiveTag.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "General/Logger.h"

namespace {

[[nodiscard]] constexpr std::size_t BusIndex(const AudioBus bus) noexcept { return static_cast<std::size_t>(bus); }

[[nodiscard]] bool IsPlayableBus(const AudioBus bus) noexcept {
  return bus == AudioBus::Music || bus == AudioBus::Sfx || bus == AudioBus::Ambience || bus == AudioBus::Ui;
}

[[nodiscard]] float SanitizeGain(const float gain) noexcept {
  return std::isfinite(gain) ? std::max(0.0F, gain) : 1.0F;
}

[[nodiscard]] float ClampAudioPitch(const float pitch) noexcept {
  return std::isfinite(pitch) ? std::clamp(pitch, 0.25F, 4.0F) : 1.0F;
}

void SDLCALL BusPostMixCallback(void* userdata, MIX_Group* /*group*/, const SDL_AudioSpec* /*spec*/, float* pcm,
                                const int samples) {
  if (userdata == nullptr || pcm == nullptr || samples <= 0) return;
  const float gain = static_cast<const std::atomic<float>*>(userdata)->load(std::memory_order_relaxed);
  if (gain == 1.0F) return;
  for (int i = 0; i < samples; ++i) {
    pcm[i] *= gain;
  }
}

template <typename TrackPool>
int CountActiveVoicesAndPrune(const TrackPool& trackPool, octarine::AudioGainRegistry& gainReg,
                              const std::string& clipId) {
  int activeVoices = 0;
  for (const auto& slot : trackPool) {
    if (!slot.track) continue;
    const bool live = slot.paused || MIX_TrackPlaying(slot.track) || MIX_TrackPaused(slot.track);
    if (!live) {
      gainReg.active_track_clips.erase(slot.track);
      continue;
    }
    const auto it = gainReg.active_track_clips.find(slot.track);
    if (it != gainReg.active_track_clips.end() && it->second == clipId) {
      ++activeVoices;
    }
  }
  return activeVoices;
}

void SyncPlayingTrackParams(MIX_Track* track, const AudioSourceComponent& source, AudioSinkComponent& sink) {
  if (!source.spatial) {
    const float gain = SanitizeGain(source.volume) * sink.replayGain;
    if (gain != sink.lastGain) {
      MIX_SetTrackGain(track, gain);
      sink.lastGain = gain;
    }
  }
  if (!source.doppler) {
    const float pitch = ClampAudioPitch(source.pitch);
    if (pitch != sink.lastRatio) {
      MIX_SetTrackFrequencyRatio(track, pitch);
      sink.lastRatio = pitch;
    }
  }
}

[[nodiscard]] bool PlayTrackWithLoop(MIX_Track* track, const bool loop) {
  SDL_PropertiesID props = 0;
  if (loop) {
    props = SDL_CreateProperties();
    SDL_SetNumberProperty(props, MIX_PROP_PLAY_LOOPS_NUMBER, -1);
  }
  const bool ok = MIX_PlayTrack(track, props);
  if (props != 0) SDL_DestroyProperties(props);
  return ok;
}

}  // namespace

float AudioSystem::DuckEnvelope::Evaluate() const noexcept {
  const float target = std::clamp(targetGain, 0.0F, 1.0F);
  if (elapsedSec < 0.0F) return 1.0F;
  if (elapsedSec < attackSec) {
    const float t = (attackSec > 0.0F) ? (elapsedSec / attackSec) : 1.0F;
    return 1.0F + (target - 1.0F) * std::clamp(t, 0.0F, 1.0F);
  }
  const float holdEnd = attackSec + holdSec;
  if (elapsedSec <= holdEnd) {
    return target;
  }
  const float releaseElapsed = elapsedSec - holdEnd;
  if (releaseSec > 0.0F && releaseElapsed < releaseSec) {
    const float t = std::clamp(releaseElapsed / releaseSec, 0.0F, 1.0F);
    return target + (1.0F - target) * t;
  }
  return 1.0F;
}

bool AudioSystem::DuckEnvelope::IsFinished() const noexcept { return elapsedSec >= (attackSec + holdSec + releaseSec); }

void AudioSystem::AudioSystemState::StopIfMatchingGeneration(const AudioTrackCache::Entry& entry) {
  if (!entry.track) return;
  for (TrackSlot& slot : track_pool) {
    if (slot.track == entry.track) {
      if (slot.generation == entry.generation) {
        MIX_StopTrack(entry.track, 0);
        slot.paused = false;
        slot.stemOwned = false;
      }
      break;
    }
  }
}

void AudioSystem::AudioSystemState::DestroyMixerResources() {
  stem_groups.clear();
  for (TrackSlot& slot : track_pool) {
    if (slot.track) {
      MIX_DestroyTrack(slot.track);
    }
  }
  track_pool.clear();

  for (BusState& bus : buses) {
    if (bus.group) {
      MIX_SetGroupPostMixCallback(bus.group, nullptr, nullptr);
      MIX_DestroyGroup(bus.group);
      bus.group = nullptr;
    }
  }

  if (mixer) {
    MIX_DestroyMixer(mixer);
    mixer = nullptr;
  }
}

AudioSystem::AudioSystemState::~AudioSystemState() {
  DestroyMixerResources();
  if (mixer_initialized) {
    MIX_Quit();
    mixer_initialized = false;
  }
}

// Never dereference registry_ in ~AudioSystem(): during Registry::~Registry() (or stack-unwound
// tests where Registry is destroyed first), registry_->singletons_ may already be freed.
AudioSystem::~AudioSystem() { state_.reset(); }

std::optional<AudioBus> AudioSystem::ParseBusName(const std::string_view name) noexcept {
  constexpr auto kEq = [](const std::string_view a, const std::string_view b) noexcept {
    return std::ranges::equal(a, b, [](const char x, const char y) noexcept {
      return ((x >= 'A' && x <= 'Z') ? static_cast<char>(x + ('a' - 'A')) : x) == y;
    });
  };
  if (kEq(name, "master")) return AudioBus::Master;
  if (kEq(name, "music")) return AudioBus::Music;
  if (kEq(name, "sfx")) return AudioBus::Sfx;
  if (kEq(name, "ambience")) return AudioBus::Ambience;
  if (kEq(name, "ui")) return AudioBus::Ui;
  return std::nullopt;
}

std::string_view AudioSystem::BusName(const AudioBus bus) noexcept {
  switch (bus) {
    case AudioBus::Master:
      return "master";
    case AudioBus::Music:
      return "music";
    case AudioBus::Sfx:
      return "sfx";
    case AudioBus::Ambience:
      return "ambience";
    case AudioBus::Ui:
      return "ui";
    case AudioBus::Count:
      break;
  }
  return "sfx";
}

bool AudioSystem::Init(Registry* registry, const std::unique_ptr<EventBus>& eventBus) {
  registry_ = registry;

  auto& engineOptions = registry_->Get<GameConfig>().GetEngineOptions();
  const int trackPoolInitial = std::max(1, engineOptions.audioTrackPoolInitial);
  const int trackPoolMax = std::max(trackPoolInitial, engineOptions.audioTrackPoolMax);

  // On any audio-stack init failure, flip audioEnabled off so per-frame audio gates short-circuit
  // and AssetManager skips audio acquires silently (no per-clip "no mixer" errors). One Error +
  // one Warn at startup is the user-visible signal; everything downstream stays quiet.
  if (!MIX_Init()) {
    Logger::Error("MIX_Init failed: " + std::string(SDL_GetError()));
    engineOptions.audioEnabled = false;
    return false;
  }

  MIX_Mixer* mixer = MIX_CreateMixerDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, nullptr);
  if (!mixer) {
    Logger::Error("MIX_CreateMixerDevice failed: " + std::string(SDL_GetError()));
    MIX_Quit();
    engineOptions.audioEnabled = false;
    return false;
  }

  state_ = std::make_shared<AudioSystemState>();
  state_->mixer_initialized = true;
  state_->mixer = mixer;
  state_->track_pool_initial = trackPoolInitial;
  state_->track_pool_max = trackPoolMax;

  for (BusState& bus : state_->buses) {
    bus.groupEffectiveGain = std::make_unique<std::atomic<float>>(1.0F);
  }
  CreateBusGroupsAndPool();
  SyncBusGroupGains();

  registry_->Set<AudioSystem*>(this);
  audio_subscription_ = eventBus->SubscribeEvent<AudioSystem, AudioPlayEvent>(this, &AudioSystem::OnAudioPlay);

  if (auto* trackCache = registry_->TryGet<AudioTrackCache>()) {
    std::weak_ptr<AudioSystemState> weakState = state_;
    trackCache->SetStopCallback([weakState](const AudioTrackCache::Entry& entry) {
      if (const auto state = weakState.lock()) {
        state->StopIfMatchingGeneration(entry);
      }
    });
  }

  Logger::Info("AudioSystem initialized; track pool size = " + std::to_string(state_->track_pool.size()) +
               ", max = " + std::to_string(trackPoolMax));
  return true;
}

void AudioSystem::CreateBusGroupsAndPool() {
  if (!state_ || !state_->mixer) return;

  for (const AudioBus bus : {AudioBus::Music, AudioBus::Sfx, AudioBus::Ambience, AudioBus::Ui}) {
    BusState& busState = state_->buses[BusIndex(bus)];
    if (!busState.groupEffectiveGain) {
      busState.groupEffectiveGain = std::make_unique<std::atomic<float>>(1.0F);
    }
    busState.group = MIX_CreateGroup(state_->mixer);
    if (busState.group != nullptr) {
      MIX_SetGroupPostMixCallback(busState.group, &BusPostMixCallback, busState.groupEffectiveGain.get());
    } else {
      Logger::Warn("MIX_CreateGroup failed for bus '" + std::string(BusName(bus)) +
                   "': " + std::string(SDL_GetError()));
    }
  }

  state_->track_pool.reserve(static_cast<std::size_t>(state_->track_pool_initial));
  for (int i = 0; i < state_->track_pool_initial; ++i) {
    if (MIX_Track* track = MIX_CreateTrack(state_->mixer)) {
      TrackSlot slot{};
      slot.track = track;
      state_->track_pool.push_back(slot);
    } else {
      Logger::Warn("MIX_CreateTrack failed at slot " + std::to_string(i) + ": " + std::string(SDL_GetError()));
      break;
    }
  }
}

void AudioSystem::Shutdown() {
  if (registry_ != nullptr) {
    if (auto* selfPtr = registry_->TryGet<AudioSystem*>(); selfPtr != nullptr && *selfPtr == this) {
      *selfPtr = nullptr;
    }
    registry_ = nullptr;
  }
  state_.reset();
}

void AudioSystem::AssignTrackToBus(TrackSlot& slot, const AudioBus bus) const {
  const AudioBus resolved = IsPlayableBus(bus) ? bus : AudioBus::Sfx;
  slot.bus = resolved;
  if (state_ && slot.track != nullptr) {
    MIX_Group* group = state_->buses[BusIndex(resolved)].group;
    if (group != nullptr) {
      MIX_SetTrackGroup(slot.track, group);
    }
  }
}

void AudioSystem::SyncBusGroupGains() const {
  if (!state_) return;
  const float masterEffective = GetEffectiveBusGain(AudioBus::Master);
  for (const AudioBus bus : {AudioBus::Music, AudioBus::Sfx, AudioBus::Ambience, AudioBus::Ui}) {
    const BusState& busState = state_->buses[BusIndex(bus)];
    if (busState.groupEffectiveGain) {
      const float effective = masterEffective * busState.volume * GetBusDuckGain(bus);
      busState.groupEffectiveGain->store(effective, std::memory_order_relaxed);
    }
  }
}

void AudioSystem::SetBusVolume(const AudioBus bus, const float gain) {
  if (!state_ || bus == AudioBus::Count) return;
  BusState& busState = state_->buses[BusIndex(bus)];
  busState.volume = SanitizeGain(gain);
  busState.fading = false;
  SyncBusGroupGains();
}

float AudioSystem::GetBusVolume(const AudioBus bus) const noexcept {
  if (!state_ || bus == AudioBus::Count) return 1.0F;
  return state_->buses[BusIndex(bus)].volume;
}

float AudioSystem::GetBusDuckGain(const AudioBus bus) const noexcept {
  if (!state_ || bus == AudioBus::Count) return 1.0F;
  float duck = 1.0F;
  for (const DuckEnvelope& env : state_->buses[BusIndex(bus)].ducks) {
    duck *= env.Evaluate();
  }
  return duck;
}

float AudioSystem::GetEffectiveBusGain(const AudioBus bus) const noexcept {
  if (!state_ || bus == AudioBus::Count) return 1.0F;
  const float masterGain = state_->buses[BusIndex(AudioBus::Master)].volume * GetBusDuckGain(AudioBus::Master);
  if (bus == AudioBus::Master) {
    return masterGain;
  }
  return masterGain * state_->buses[BusIndex(bus)].volume * GetBusDuckGain(bus);
}

float AudioSystem::ComputeEffectiveGain(const AudioBus bus, const float trackGain,
                                        const float replayGain) const noexcept {
  return GetEffectiveBusGain(bus) * SanitizeGain(trackGain) * SanitizeGain(replayGain);
}

void AudioSystem::FadeBus(const AudioBus bus, const float targetGain, const float durationSec) {
  if (!state_ || bus == AudioBus::Count) return;
  const float clampedTarget = SanitizeGain(targetGain);
  if (!std::isfinite(durationSec) || durationSec <= 0.0F) {
    SetBusVolume(bus, clampedTarget);
    return;
  }
  BusState& busState = state_->buses[BusIndex(bus)];
  busState.fading = true;
  busState.fadeStart = busState.volume;
  busState.fadeTarget = clampedTarget;
  busState.fadeDuration = durationSec;
  busState.fadeElapsed = 0.0F;
}

bool AudioSystem::IsBusPaused(const AudioBus bus) const noexcept {
  if (!state_ || bus == AudioBus::Count) return false;
  return state_->buses[BusIndex(bus)].paused;
}

bool AudioSystem::IsBusEffectivelyPaused(const AudioBus bus) const noexcept {
  if (!state_ || bus == AudioBus::Count) return false;
  return state_->buses[BusIndex(AudioBus::Master)].paused || state_->buses[BusIndex(bus)].paused;
}

void AudioSystem::PauseBus(const AudioBus bus) {
  if (!state_ || bus == AudioBus::Count) return;
  state_->buses[BusIndex(bus)].paused = true;
  for (TrackSlot& slot : state_->track_pool) {
    if (!slot.track) continue;
    const bool matches = (bus == AudioBus::Master) || (slot.bus == bus);
    if (!matches) continue;
    if (MIX_TrackPlaying(slot.track) || MIX_TrackPaused(slot.track)) {
      MIX_PauseTrack(slot.track);
      slot.paused = true;
    }
  }
}

void AudioSystem::ResumeBus(const AudioBus bus) {
  if (!state_ || bus == AudioBus::Count) return;
  state_->buses[BusIndex(bus)].paused = false;
  for (TrackSlot& slot : state_->track_pool) {
    if (!slot.track || !slot.paused) continue;
    const bool matches = (bus == AudioBus::Master) || (slot.bus == bus);
    if (!matches || IsBusEffectivelyPaused(slot.bus)) continue;
    MIX_ResumeTrack(slot.track);
    slot.paused = false;
  }
}

void AudioSystem::StopStemGroupsOnBus(const AudioBus bus) {
  for (auto it = state_->stem_groups.begin(); it != state_->stem_groups.end();) {
    if (bus == AudioBus::Master || it->second.bus == bus) {
      ReleaseStemGroupTracks(it->second);
      it = state_->stem_groups.erase(it);
    } else {
      ++it;
    }
  }
}

void AudioSystem::StopPoolTracksOnBus(const AudioBus bus) {
  auto* gainReg = registry_ ? registry_->TryGet<octarine::AudioGainRegistry>() : nullptr;
  for (TrackSlot& slot : state_->track_pool) {
    if (!slot.track) continue;
    const bool matches = (bus == AudioBus::Master) || (slot.bus == bus);
    if (!matches) continue;
    if (slot.paused || MIX_TrackPlaying(slot.track) || MIX_TrackPaused(slot.track)) {
      MIX_StopTrack(slot.track, 0);
    }
    slot.paused = false;
    slot.stemOwned = false;
    if (gainReg != nullptr) {
      gainReg->active_track_clips.erase(slot.track);
    }
  }
}

void AudioSystem::StopBus(const AudioBus bus) {
  if (!state_ || bus == AudioBus::Count) return;
  StopStemGroupsOnBus(bus);
  StopPoolTracksOnBus(bus);
}

void AudioSystem::DuckBus(const AudioBus bus, const float targetGain, const float attackSec, const float holdSec,
                          const float releaseSec) {
  if (!state_ || bus == AudioBus::Count) return;
  constexpr std::size_t kMaxDuckEnvelopes = 16;
  auto& ducks = state_->buses[BusIndex(bus)].ducks;
  if (ducks.size() >= kMaxDuckEnvelopes) {
    ducks.erase(ducks.begin());
  }
  DuckEnvelope env{};
  env.targetGain = std::clamp(std::isfinite(targetGain) ? targetGain : 1.0F, 0.0F, 1.0F);
  env.attackSec = (std::isfinite(attackSec) && attackSec >= 0.0F) ? attackSec : 0.0F;
  env.holdSec = (std::isfinite(holdSec) && holdSec >= 0.0F) ? holdSec : 0.0F;
  env.releaseSec = (std::isfinite(releaseSec) && releaseSec >= 0.0F) ? releaseSec : 0.0F;
  env.elapsedSec = 0.0F;
  ducks.push_back(env);
  SyncBusGroupGains();
}

void AudioSystem::UpdateBusFadesAndDucks(const float dt) {
  bool changed = false;
  for (BusState& bus : state_->buses) {
    if (bus.fading) {
      bus.fadeElapsed += dt;
      if (bus.fadeElapsed >= bus.fadeDuration) {
        bus.volume = bus.fadeTarget;
        bus.fading = false;
      } else {
        const float t = std::clamp(bus.fadeElapsed / bus.fadeDuration, 0.0F, 1.0F);
        bus.volume = bus.fadeStart + (bus.fadeTarget - bus.fadeStart) * t;
      }
      changed = true;
    }
    if (!bus.ducks.empty()) {
      for (DuckEnvelope& env : bus.ducks) {
        env.elapsedSec += dt;
      }
      std::erase_if(bus.ducks, [](const DuckEnvelope& env) { return env.IsFinished(); });
      changed = true;
    }
  }
  if (changed) {
    SyncBusGroupGains();
  }
}

bool AudioSystem::AdvanceStemGroupFades(StemGroupState& group, const float dt) {
  bool anyFading = false;
  for (StemTrackState& stem : group.stems) {
    if (!stem.fading) continue;
    stem.fadeElapsed += dt;
    if (stem.fadeElapsed >= stem.fadeDuration) {
      stem.currentGain = stem.targetGain;
      stem.fading = false;
    } else {
      const float t = std::clamp(stem.fadeElapsed / stem.fadeDuration, 0.0F, 1.0F);
      stem.currentGain = stem.startGain + (stem.targetGain - stem.startGain) * t;
      anyFading = true;
    }
    if (stem.track != nullptr) {
      MIX_SetTrackGain(stem.track, stem.currentGain * stem.replayGain);
    }
  }
  return anyFading;
}

void AudioSystem::UpdateStemFades(const float dt) {
  for (auto it = state_->stem_groups.begin(); it != state_->stem_groups.end();) {
    StemGroupState& group = it->second;
    const bool anyFading = AdvanceStemGroupFades(group, dt);
    if (group.stopping && !anyFading) {
      ReleaseStemGroupTracks(group);
      it = state_->stem_groups.erase(it);
    } else {
      ++it;
    }
  }
}

void AudioSystem::UpdateMixer(const float dt) {
  if (!state_ || !std::isfinite(dt) || dt < 0.0F) return;
  UpdateBusFadesAndDucks(dt);
  UpdateStemFades(dt);
}

void AudioSystem::ReleaseStemGroupTracks(const StemGroupState& group) {
  if (!state_) return;
  for (const StemTrackState& stem : group.stems) {
    if (!stem.track) continue;
    for (TrackSlot& slot : state_->track_pool) {
      if (slot.track == stem.track && slot.generation == stem.generation) {
        MIX_StopTrack(slot.track, 0);
        slot.paused = false;
        slot.stemOwned = false;
        break;
      }
    }
  }
}

bool AudioSystem::PopulateStemGroupTracks(const std::string& groupName, const std::vector<AudioStemSpec>& stems,
                                          const std::vector<MIX_Audio*>& clips, const AudioBus resolvedBus,
                                          const float fadeInSec, StemGroupState& group) {
  const bool useFadeIn = std::isfinite(fadeInSec) && fadeInSec > 0.0F;
  for (std::size_t i = 0; i < stems.size(); ++i) {
    const Acquired acq = AcquireTrack(resolvedBus);
    if (!acq.track || !acq.slot) {
      ReleaseStemGroupTracks(group);
      Logger::Warn("AudioSystem::PlayStems: track pool exhausted for group '" + groupName + "'");
      return false;
    }
    acq.slot->stemOwned = true;
    const float targetGain = SanitizeGain(stems[i].gain);
    const float initialGain = useFadeIn ? 0.0F : targetGain;
    const float replayGain = ResolveClipReplayGain(stems[i].asset);
    acq.slot->trackGain = initialGain;
    acq.slot->replayGain = replayGain;

    if (!MIX_SetTrackAudio(acq.track, clips[i])) {
      acq.slot->stemOwned = false;
      ReleaseStemGroupTracks(group);
      Logger::Warn("AudioSystem::PlayStems: MIX_SetTrackAudio failed for " + stems[i].asset);
      return false;
    }
    MIX_SetTrackGain(acq.track, initialGain * replayGain);
    MIX_SetTrackFrequencyRatio(acq.track, 1.0F);

    StemTrackState trackState{};
    trackState.name = stems[i].name.empty() ? stems[i].asset : stems[i].name;
    trackState.track = acq.track;
    trackState.generation = acq.generation;
    trackState.currentGain = initialGain;
    trackState.startGain = initialGain;
    trackState.targetGain = targetGain;
    trackState.fadeDuration = useFadeIn ? fadeInSec : 0.0F;
    trackState.replayGain = replayGain;
    trackState.fading = useFadeIn;
    group.stems.push_back(std::move(trackState));
  }
  return true;
}

bool AudioSystem::StartStemGroupLocked(StemGroupState& group, const std::vector<AudioStemSpec>& stems,
                                       const bool busPaused) {
  bool allPlayed = true;
  MIX_LockMixer(state_->mixer);
  for (std::size_t i = 0; i < group.stems.size(); ++i) {
    if (!PlayTrackWithLoop(group.stems[i].track, stems[i].loop)) {
      allPlayed = false;
      break;
    }
    if (busPaused) {
      MIX_PauseTrack(group.stems[i].track);
    }
  }
  MIX_UnlockMixer(state_->mixer);
  return allPlayed;
}

void AudioSystem::MarkStemGroupTracksPaused(const StemGroupState& group) {
  for (const StemTrackState& stem : group.stems) {
    for (TrackSlot& slot : state_->track_pool) {
      if (slot.track == stem.track && slot.generation == stem.generation) {
        slot.paused = true;
        break;
      }
    }
  }
}

bool AudioSystem::PlayStems(const std::string& groupName, const std::vector<AudioStemSpec>& stems,
                            const AudioStemPlayOptions& opts) {
  if (!state_ || !state_->mixer || !registry_ || groupName.empty() || stems.empty()) return false;
  const auto* cfg = registry_->TryGet<GameConfig>();
  if (cfg != nullptr && !cfg->GetEngineOptions().audioEnabled) return false;
  auto* assetManager = registry_->TryGet<AssetManager>();
  if (assetManager == nullptr) return false;

  if (const auto existing = state_->stem_groups.find(groupName); existing != state_->stem_groups.end()) {
    ReleaseStemGroupTracks(existing->second);
    state_->stem_groups.erase(existing);
  }

  std::vector<MIX_Audio*> clips;
  clips.reserve(stems.size());
  for (const AudioStemSpec& spec : stems) {
    MIX_Audio* clip = assetManager->GetAudioClip(spec.asset);
    if (clip == nullptr) {
      Logger::Warn("AudioSystem::PlayStems: clip not found: " + spec.asset);
      return false;
    }
    clips.push_back(clip);
  }

  const AudioBus resolvedBus = IsPlayableBus(opts.bus) ? opts.bus : AudioBus::Music;
  StemGroupState group{};
  group.bus = resolvedBus;
  group.stems.reserve(stems.size());
  if (!PopulateStemGroupTracks(groupName, stems, clips, resolvedBus, opts.fadeInSec, group)) {
    return false;
  }

  const bool busPaused = IsBusEffectivelyPaused(resolvedBus);
  if (!StartStemGroupLocked(group, stems, busPaused)) {
    ReleaseStemGroupTracks(group);
    Logger::Warn("AudioSystem::PlayStems: MIX_PlayTrack failed for group '" + groupName + "'");
    return false;
  }
  if (busPaused) {
    MarkStemGroupTracksPaused(group);
  }

  state_->stem_groups.emplace(groupName, std::move(group));
  return true;
}

bool AudioSystem::SetStemGain(const std::string& groupName, const std::string& stemName, const float targetGain,
                              const float fadeSec) {
  if (!state_) return false;
  const auto it = state_->stem_groups.find(groupName);
  if (it == state_->stem_groups.end()) return false;
  const float clampedTarget = SanitizeGain(targetGain);
  for (StemTrackState& stem : it->second.stems) {
    if (stem.name != stemName) continue;
    if (!std::isfinite(fadeSec) || fadeSec <= 0.0F) {
      stem.currentGain = clampedTarget;
      stem.targetGain = clampedTarget;
      stem.fading = false;
      if (stem.track != nullptr) {
        MIX_SetTrackGain(stem.track, stem.currentGain * stem.replayGain);
      }
    } else {
      stem.startGain = stem.currentGain;
      stem.targetGain = clampedTarget;
      stem.fadeDuration = fadeSec;
      stem.fadeElapsed = 0.0F;
      stem.fading = true;
    }
    return true;
  }
  return false;
}

void AudioSystem::StopStems(const std::string& groupName, const float fadeSec) {
  if (!state_) return;
  const auto it = state_->stem_groups.find(groupName);
  if (it == state_->stem_groups.end()) return;
  if (!std::isfinite(fadeSec) || fadeSec <= 0.0F) {
    ReleaseStemGroupTracks(it->second);
    state_->stem_groups.erase(it);
    return;
  }
  it->second.stopping = true;
  for (StemTrackState& stem : it->second.stems) {
    stem.startGain = stem.currentGain;
    stem.targetGain = 0.0F;
    stem.fadeDuration = fadeSec;
    stem.fadeElapsed = 0.0F;
    stem.fading = true;
  }
}

bool AudioSystem::HasStemGroup(const std::string& groupName) const {
  return state_ && state_->stem_groups.contains(groupName);
}

float AudioSystem::GetStemGain(const std::string& groupName, const std::string& stemName) const {
  if (!state_) return 0.0F;
  const auto it = state_->stem_groups.find(groupName);
  if (it == state_->stem_groups.end()) return 0.0F;
  for (const StemTrackState& stem : it->second.stems) {
    if (stem.name == stemName) return stem.currentGain;
  }
  return 0.0F;
}

void AudioSystem::OnSceneUnload() {
  StopBus(AudioBus::Master);
  if (registry_ != nullptr) {
    if (auto* gainReg = registry_->TryGet<octarine::AudioGainRegistry>()) {
      gainReg->active_track_clips.clear();
    }
  }
}

bool AudioSystem::HandleAudioDeviceEvent(const SDL_AudioDeviceEvent& event) {
  if (!state_ || event.recording) return false;

  if (event.type == SDL_EVENT_AUDIO_DEVICE_REMOVED) {
    int playbackCount = 0;
    if (SDL_AudioDeviceID* devs = SDL_GetAudioPlaybackDevices(&playbackCount)) {
      SDL_free(devs);
    }
    if (playbackCount == 0 || event.which == 0 || state_->mixer == nullptr) {
      state_->device_lost = true;
      Logger::Warn("AudioSystem: playback audio device lost; awaiting reconnect");
    }
    return false;
  }

  if (event.type == SDL_EVENT_AUDIO_DEVICE_ADDED) {
    if (state_->device_lost || state_->mixer == nullptr) {
      return RecoverAudioDevice();
    }
  }
  return false;
}

bool AudioSystem::RecoverAudioDevice() {
  if (!state_) return false;

  if (registry_ != nullptr) {
    if (auto* gainReg = registry_->TryGet<octarine::AudioGainRegistry>()) {
      gainReg->active_track_clips.clear();
    }
    if (auto* trackCache = registry_->TryGet<AudioTrackCache>()) {
      trackCache->Clear();
    }
  }

  state_->DestroyMixerResources();

  MIX_Mixer* newMixer = MIX_CreateMixerDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, nullptr);
  if (!newMixer) {
    Logger::Warn("AudioSystem: hotplug recovery MIX_CreateMixerDevice failed: " + std::string(SDL_GetError()));
    state_->device_lost = true;
    return false;
  }

  state_->mixer = newMixer;
  CreateBusGroupsAndPool();
  SyncBusGroupGains();

  if (registry_ != nullptr) {
    if (auto* ctx = registry_->TryGet<EngineContext>()) {
      ctx->mixer = newMixer;
    }
    if (const auto* cfg = registry_->TryGet<GameConfig>()) {
      const auto& opts = cfg->GetEngineOptions();
      MIX_SetMixerGain(newMixer, opts.audioEnabled ? std::max(0.0F, opts.masterVolume) : 0.0F);
    }
  }

  state_->device_lost = false;
  ++state_->device_recovery_count;
  Logger::Info("AudioSystem: recovered audio mixer after device reconnect (tracks = " +
               std::to_string(state_->track_pool.size()) + ")");
  return true;
}

float AudioSystem::ResolveClipReplayGain(const std::string& clipId) const {
  if (registry_ == nullptr) return 1.0F;
  const auto* assets = registry_->TryGet<AssetManager>();
  if (assets == nullptr) return 1.0F;
  const CatalogEntry* entry = assets->GetCatalog().Find(clipId);
  if (entry == nullptr || entry->type != AssetType::Audio) return 1.0F;
  return (std::isfinite(entry->replayGain) && entry->replayGain > 0.0F) ? entry->replayGain : 1.0F;
}

std::size_t AudioSystem::PausedTrackCount() const noexcept {
  if (!state_) return 0U;
  std::size_t count = 0;
  for (const TrackSlot& slot : state_->track_pool) {
    if (slot.track != nullptr && (slot.paused || MIX_TrackPaused(slot.track))) {
      ++count;
    }
  }
  return count;
}

bool AudioSystem::IsTrackPausedInSlot(const MIX_Track* track) const noexcept {
  if (!state_ || track == nullptr) return false;
  for (const TrackSlot& slot : state_->track_pool) {
    if (slot.track == track) return slot.paused;
  }
  return false;
}

bool AudioSystem::IsTrackLiveOrPaused(const MIX_Track* track) const noexcept {
  if (track == nullptr) return false;
  // MIX_TrackPlaying() returns false for paused tracks in SDL3_mixer; always check paused state.
  auto* mutableTrack = const_cast<MIX_Track*>(track);
  return IsTrackPausedInSlot(track) || MIX_TrackPlaying(mutableTrack) || MIX_TrackPaused(mutableTrack);
}

bool AudioSystem::SinkOwnsTrack(const AudioTrackCache::Entry& entry) const {
  if (!state_ || !entry.track) return false;
  for (const TrackSlot& slot : state_->track_pool) {
    if (slot.track == entry.track) return slot.generation == entry.generation;
  }
  return false;
}

AudioSystem::Acquired AudioSystem::AcquireTrack(const AudioBus bus) {
  if (!state_ || !state_->mixer) return {};

  for (TrackSlot& slot : state_->track_pool) {
    if (!slot.track) continue;
    const bool inUse = slot.paused || slot.stemOwned || MIX_TrackPlaying(slot.track) || MIX_TrackPaused(slot.track);
    if (!inUse) {
      ++slot.generation;
      slot.paused = false;
      slot.stemOwned = false;
      slot.trackGain = 1.0F;
      slot.replayGain = 1.0F;
      AssignTrackToBus(slot, bus);
      return {slot.track, slot.generation, &slot};
    }
  }

  if (std::cmp_less(state_->track_pool.size(), state_->track_pool_max)) {
    if (MIX_Track* track = MIX_CreateTrack(state_->mixer)) {
      TrackSlot slot{};
      slot.track = track;
      slot.generation = 1;
      state_->track_pool.push_back(slot);
      TrackSlot& pushed = state_->track_pool.back();
      AssignTrackToBus(pushed, bus);
      return {pushed.track, pushed.generation, &pushed};
    }
    Logger::Warn("MIX_CreateTrack failed during pool expansion: " + std::string(SDL_GetError()));
  }

  return {};
}

AudioBus AudioSystem::ResolveSourceBus(const std::string& clipId) const {
  if (registry_ == nullptr) return AudioBus::Sfx;
  const auto* gainReg = registry_->TryGet<octarine::AudioGainRegistry>();
  if (gainReg != nullptr) {
    const auto it = gainReg->clip_buses.find(clipId);
    const auto parsed = (it != gainReg->clip_buses.end()) ? ParseBusName(it->second) : std::nullopt;
    if (parsed) {
      return IsPlayableBus(*parsed) ? *parsed : AudioBus::Sfx;
    }
  }
  const auto* assets = registry_->TryGet<AssetManager>();
  const CatalogEntry* entry = (assets != nullptr) ? assets->GetCatalog().Find(clipId) : nullptr;
  if (entry != nullptr && entry->type == AssetType::Audio && entry->stream) {
    return AudioBus::Music;
  }
  return AudioBus::Sfx;
}

namespace {

AudioBus ResolvePlayEventBus(const octarine::AudioGainRegistry* gainReg, const AudioPlayEvent& event) {
  const std::string busStr = (gainReg != nullptr) ? gainReg->ResolveEventBus(event) : event.bus;
  const auto parsed = AudioSystem::ParseBusName(busStr);
  return (parsed && *parsed != AudioBus::Master && *parsed != AudioBus::Count) ? *parsed : AudioBus::Sfx;
}

}  // namespace

void AudioSystem::OnAudioPlay(const AudioPlayEvent& event) {
  if (!state_ || !state_->mixer || !registry_) return;

  const auto& engineOptions = registry_->Get<GameConfig>().GetEngineOptions();
  if (!engineOptions.audioEnabled) return;

  auto* gainReg = registry_->TryGet<octarine::AudioGainRegistry>();
  const AudioBus bus = ResolvePlayEventBus(gainReg, event);

  auto& assetManager = registry_->Get<AssetManager>();
  MIX_Audio* clip = assetManager.GetAudioClip(event.clipId);
  if (!clip) return;

  const std::uint64_t nowNs = SDL_GetTicksNS();
  if (gainReg != nullptr) {
    const int activeVoices = CountActiveVoicesAndPrune(state_->track_pool, *gainReg, event.clipId);
    if (gainReg->ShouldThrottleClip(event.clipId, nowNs, activeVoices)) {
      return;
    }
  }

  const float replayGain = ResolveClipReplayGain(event.clipId);
  const float trackGain = SanitizeGain(event.volume);

  const Acquired acquired = AcquireTrack(bus);
  if (!acquired.track || !acquired.slot) {
    Logger::Warn("Audio track pool exhausted (cap " + std::to_string(state_->track_pool_max) + "); dropping " +
                 event.clipId);
    return;
  }

  acquired.slot->trackGain = trackGain;
  acquired.slot->replayGain = replayGain;

  if (!MIX_SetTrackAudio(acquired.track, clip)) {
    Logger::Warn("MIX_SetTrackAudio failed for " + event.clipId + ": " + std::string(SDL_GetError()));
    return;
  }
  MIX_SetTrackGain(acquired.track, trackGain * replayGain);
  MIX_SetTrackFrequencyRatio(acquired.track, ClampAudioPitch(event.pitch));
  if (!MIX_PlayTrack(acquired.track, 0)) {
    Logger::Warn("MIX_PlayTrack failed for " + event.clipId + ": " + std::string(SDL_GetError()));
    return;
  }
  if (IsBusEffectivelyPaused(bus)) {
    MIX_PauseTrack(acquired.track);
    acquired.slot->paused = true;
  }
  if (gainReg != nullptr) {
    gainReg->RecordClipPlayed(acquired.track, event.clipId, nowNs);
  }
}

void AudioSystem::operator()(Entity entity, AudioSourceComponent& source) {
  if (!registry_) return;

  if (source.stopRequested) {
    HandleStopRequest(entity, source);
    return;
  }

  if (!state_ || !state_->mixer || !registry_->Get<GameConfig>().GetEngineOptions().audioEnabled) return;

  if (!track_cache_) track_cache_ = &registry_->Get<AudioTrackCache>();

  if (!registry_->HasComponent<AudioSinkComponent>(entity)) {
    SpawnSinkForSource(entity, source);
    return;
  }

  auto& sink = registry_->GetComponent<AudioSinkComponent>(entity);
  if (sink.finished) return;

  const AudioTrackCache::Entry* entry = track_cache_->Lookup(entity);
  // Validate the cached track is still ours and either playing or paused.
  // If track_cache_ was cleared (for example during hotplug recovery), fall through so the sink
  // finishes cleanly instead of stranding the entity forever.
  if (entry != nullptr && entry->track != nullptr && SinkOwnsTrack(*entry) && IsTrackLiveOrPaused(entry->track)) {
    const bool paused = IsTrackPausedInSlot(entry->track) || MIX_TrackPaused(entry->track);
    if (!paused) {
      SyncPlayingTrackParams(entry->track, source, sink);
    }
    return;
  }

  sink.finished = true;
  track_cache_->Forget(entity);

  if (source.despawnOnFinish) {
    cmd_buffer_.EmplaceBlam(entity);
  }
}

void AudioSystem::HandleStopRequest(Entity entity, AudioSourceComponent& source) {
  source.stopRequested = false;
  source.playOnSpawn = false;
  source.playbackOffsetFrames = -1;
  if (!track_cache_) {
    track_cache_ = registry_->TryGet<AudioTrackCache>();
  }
  if (registry_->HasComponent<AudioSinkComponent>(entity)) {
    auto& sink = registry_->GetComponent<AudioSinkComponent>(entity);
    if (!sink.finished) {
      if (track_cache_ != nullptr) {
        if (const AudioTrackCache::Entry* entry = track_cache_->Lookup(entity);
            entry && entry->track && SinkOwnsTrack(*entry)) {
          state_->StopIfMatchingGeneration(*entry);
        }
        track_cache_->Forget(entity);
      }
      sink.finished = true;
    }
  }
  if (source.despawnOnFinish) {
    cmd_buffer_.EmplaceBlam(entity);
  }
}

void AudioSystem::SpawnSinkForSource(Entity entity, AudioSourceComponent& source) {
  if (source.spatial && !registry_->HasTag<AudioActiveTag>(entity)) return;

  const bool resumingFromCull = source.playbackOffsetFrames >= 0;
  if (!source.playOnSpawn && !resumingFromCull) return;

  auto& assetManager = registry_->Get<AssetManager>();
  MIX_Audio* clip = assetManager.GetAudioClip(source.clipId);
  if (!clip) {
    Logger::Warn("AudioSystem: Clip not found: " + source.clipId);
    AudioSinkComponent sink;
    sink.finished = true;
    cmd_buffer_.AddComponent<AudioSinkComponent>(entity, sink);
    return;
  }

  const AudioBus bus = ResolveSourceBus(source.clipId);
  const Acquired acquired = AcquireTrack(bus);
  if (!acquired.track || !acquired.slot) return;

  if (!MIX_SetTrackAudio(acquired.track, clip)) {
    Logger::Warn("MIX_SetTrackAudio failed for " + source.clipId + ": " + std::string(SDL_GetError()));
    return;
  }
  const float gain = SanitizeGain(source.volume);
  const float replayGain = ResolveClipReplayGain(source.clipId);
  const float pitch = ClampAudioPitch(source.pitch);
  acquired.slot->trackGain = gain;
  acquired.slot->replayGain = replayGain;

  MIX_SetTrackGain(acquired.track, gain * replayGain);
  MIX_SetTrackFrequencyRatio(acquired.track, pitch);

  if (!PlayTrackWithLoop(acquired.track, source.loop)) {
    Logger::Warn("MIX_PlayTrack failed for " + source.clipId + ": " + std::string(SDL_GetError()));
    return;
  }

  if (resumingFromCull) {
    MIX_SetTrackPlaybackPosition(acquired.track, source.playbackOffsetFrames);
    source.playbackOffsetFrames = -1;
  }
  if (IsBusEffectivelyPaused(bus)) {
    MIX_PauseTrack(acquired.track);
    acquired.slot->paused = true;
  }
  if (auto* gainReg = registry_->TryGet<octarine::AudioGainRegistry>()) {
    gainReg->active_track_clips.erase(acquired.track);
  }
  track_cache_->Store(entity, acquired.track, acquired.generation);
  AudioSinkComponent sink{};
  sink.replayGain = replayGain;
  sink.lastGain = gain * replayGain;
  sink.lastRatio = pitch;
  cmd_buffer_.AddComponent<AudioSinkComponent>(entity, sink);
}
