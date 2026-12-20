#include "AudioSystem.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <string>

#include "AssetManager/AssetManager.h"
#include "Audio/AudioGainRegistry.h"
#include "Components/AudioActiveTag.h"
#include "Game/GameConfig.h"
#include "General/Logger.h"

void AudioSystem::AudioSystemState::StopIfMatchingGeneration(const AudioTrackCache::Entry& entry) const {
  if (!entry.track) return;
  for (const TrackSlot& slot : track_pool) {
    if (slot.track == entry.track) {
      if (slot.generation == entry.generation) {
        MIX_StopTrack(entry.track, 0);
      }
      break;
    }
  }
}

AudioSystem::AudioSystemState::~AudioSystemState() {
  for (TrackSlot& slot : track_pool) {
    if (slot.track) MIX_DestroyTrack(slot.track);
  }
  track_pool.clear();

  if (mixer) {
    MIX_DestroyMixer(mixer);
    MIX_Quit();
  }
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
  state_->mixer = mixer;
  state_->track_pool_max = trackPoolMax;

  state_->track_pool.reserve(static_cast<std::size_t>(trackPoolInitial));
  for (int i = 0; i < trackPoolInitial; ++i) {
    if (MIX_Track* track = MIX_CreateTrack(mixer)) {
      state_->track_pool.push_back({track, 0});
    } else {
      Logger::Warn("MIX_CreateTrack failed at slot " + std::to_string(i) + ": " + std::string(SDL_GetError()));
      break;
    }
  }

  // Mixer is published onto EngineContext by Game::Setup once Init returns; AudioSystem owns
  // the pointer and exposes it via Mixer() so callers don't need a Registry round-trip.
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

void AudioSystem::Shutdown() { state_.reset(); }

bool AudioSystem::SinkOwnsTrack(const AudioTrackCache::Entry& entry) const {
  if (!state_ || !entry.track) return false;
  for (const TrackSlot& slot : state_->track_pool) {
    if (slot.track == entry.track) return slot.generation == entry.generation;
  }
  return false;
}

AudioSystem::Acquired AudioSystem::AcquireTrack() {
  if (!state_) return {};

  for (TrackSlot& slot : state_->track_pool) {
    if (slot.track && !MIX_TrackPlaying(slot.track)) {
      ++slot.generation;
      return {slot.track, slot.generation};
    }
  }

  if (static_cast<int>(state_->track_pool.size()) < state_->track_pool_max) {
    if (MIX_Track* track = MIX_CreateTrack(state_->mixer)) {
      state_->track_pool.push_back({track, 1});
      return {track, 1};
    }
    Logger::Warn("MIX_CreateTrack failed during pool expansion: " + std::string(SDL_GetError()));
  }

  return {};
}

namespace {
template <typename TrackPool>
int CountActiveVoicesAndPrune(const TrackPool& trackPool, octarine::AudioGainRegistry& gainReg,
                              const std::string& clipId) {
  int activeVoices = 0;
  for (const auto& slot : trackPool) {
    if (!slot.track) continue;
    if (!MIX_TrackPlaying(slot.track)) {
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
}  // namespace

namespace {
[[nodiscard]] float ClampAudioPitch(const float pitch) noexcept {
  return std::isfinite(pitch) ? std::clamp(pitch, 0.25F, 4.0F) : 1.0F;
}

void SyncPlayingTrackParams(MIX_Track* track, const AudioSourceComponent& source, AudioSinkComponent& sink) {
  const float gain = std::isfinite(source.volume) ? std::max(0.0F, source.volume) : 1.0F;
  MIX_SetTrackGain(track, gain);
  if (!source.doppler) {
    const float pitch = ClampAudioPitch(source.pitch);
    if (pitch != sink.lastRatio) {
      MIX_SetTrackFrequencyRatio(track, pitch);
      sink.lastRatio = pitch;
    }
  }
}
}  // namespace

void AudioSystem::OnAudioPlay(const AudioPlayEvent& event) {
  if (!state_ || !registry_) return;

  const auto& engineOptions = registry_->Get<GameConfig>().GetEngineOptions();
  if (!engineOptions.audioEnabled) return;

  auto& assetManager = registry_->Get<AssetManager>();
  MIX_Audio* clip = assetManager.GetAudioClip(event.clipId);
  if (!clip) return;

  auto* gainReg = registry_->TryGet<octarine::AudioGainRegistry>();
  const std::uint64_t nowNs = SDL_GetTicksNS();
  if (gainReg != nullptr) {
    const int activeVoices = CountActiveVoicesAndPrune(state_->track_pool, *gainReg, event.clipId);
    if (gainReg->ShouldThrottleClip(event.clipId, nowNs, activeVoices)) {
      return;
    }
  }

  // Per-track gain carries only this clip's own volume. Master volume + mute are applied at the
  // mixer level (MIX_SetMixerGain, synced each frame in Game::Update) so they affect live tracks.
  const float gain = std::max(0.0F, event.volume);

  const Acquired acquired = AcquireTrack();
  if (!acquired.track) {
    Logger::Warn("Audio track pool exhausted (cap " + std::to_string(state_->track_pool_max) + "); dropping " +
                 event.clipId);
    return;
  }

  if (!MIX_SetTrackAudio(acquired.track, clip)) {
    Logger::Warn("MIX_SetTrackAudio failed for " + event.clipId + ": " + std::string(SDL_GetError()));
    return;
  }
  MIX_SetTrackGain(acquired.track, gain);
  MIX_SetTrackFrequencyRatio(acquired.track, ClampAudioPitch(event.pitch));
  if (!MIX_PlayTrack(acquired.track, 0)) {
    Logger::Warn("MIX_PlayTrack failed for " + event.clipId + ": " + std::string(SDL_GetError()));
    return;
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

  if (!state_) return;

  const auto& engineOptions = registry_->Get<GameConfig>().GetEngineOptions();
  if (!engineOptions.audioEnabled) return;

  if (!track_cache_) track_cache_ = &registry_->Get<AudioTrackCache>();

  // No sink yet: try to acquire + start a track for this source. Split out to keep this dispatch
  // small; the existing-sink path (gain/pitch refresh / finish) stays inline below.
  if (!registry_->HasComponent<AudioSinkComponent>(entity)) {
    SpawnSinkForSource(entity, source);
    return;
  }

  auto& sink = registry_->GetComponent<AudioSinkComponent>(entity);
  if (sink.finished) return;

  const AudioTrackCache::Entry* entry = track_cache_->Lookup(entity);
  if (!entry || !entry->track) return;

  // Validate the cached track is still ours - generation guards against pool reuse stealing it
  // after our clip stopped. Treat a stolen track the same as a natural finish.
  if (SinkOwnsTrack(*entry) && MIX_TrackPlaying(entry->track)) {
    SyncPlayingTrackParams(entry->track, source, sink);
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
          MIX_StopTrack(entry->track, 0);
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
  // Spatial sources are gated by AudioCullingSystem's AudioActiveTag: an out-of-range
  // emitter has no tag, so even a resume-pending source waits here until it comes back
  // into the listener radius. Without this gate the resume + cull pair would oscillate
  // (AudioSystem re-spawns the sink, CullingSystem culls it again next frame).
  if (source.spatial && !registry_->HasTag<AudioActiveTag>(entity)) return;

  // Resume-from-cull is a second valid play trigger alongside playOnSpawn: when
  // AudioCullingSystem halts a culled emitter it stashes the frame offset on the
  // source and removes the sink, so the entity arrives here with a >=0 offset
  // waiting to be consumed.
  const bool resumingFromCull = source.playbackOffsetFrames >= 0;
  if (!source.playOnSpawn && !resumingFromCull) return;

  auto& assetManager = registry_->Get<AssetManager>();
  MIX_Audio* clip = assetManager.GetAudioClip(source.clipId);
  if (!clip) {
    Logger::Warn("AudioSystem: Clip not found: " + source.clipId);
    // Mark "tried" by attaching a finished sink — prevents per-frame retry without mutating the source.
    AudioSinkComponent sink;
    sink.finished = true;
    cmd_buffer_.AddComponent<AudioSinkComponent>(entity, sink);
    return;
  }

  const Acquired acquired = AcquireTrack();
  if (!acquired.track) return;  // pool full, retry next frame

  if (!MIX_SetTrackAudio(acquired.track, clip)) {
    Logger::Warn("MIX_SetTrackAudio failed for " + source.clipId + ": " + std::string(SDL_GetError()));
    return;
  }
  const float gain = std::max(0.0F, source.volume);
  const float pitch = ClampAudioPitch(source.pitch);
  MIX_SetTrackGain(acquired.track, gain);
  MIX_SetTrackFrequencyRatio(acquired.track, pitch);

  // SDL3_mixer: MIX_PlayTrack's second arg is an SDL_PropertiesID, not a loop count.
  // Encode looping via MIX_PROP_PLAY_LOOPS_NUMBER (-1 = infinite).
  SDL_PropertiesID props = 0;
  if (source.loop) {
    props = SDL_CreateProperties();
    SDL_SetNumberProperty(props, MIX_PROP_PLAY_LOOPS_NUMBER, -1);
  }
  const bool played = MIX_PlayTrack(acquired.track, props);
  if (props) SDL_DestroyProperties(props);
  if (!played) {
    Logger::Warn("MIX_PlayTrack failed for " + source.clipId + ": " + std::string(SDL_GetError()));
    return;
  }

  // Seek AFTER play: SDL_mixer accepts position changes on a playing track and the
  // seek-then-play path skips an extra paused-state transition.
  if (resumingFromCull) {
    MIX_SetTrackPlaybackPosition(acquired.track, source.playbackOffsetFrames);
    source.playbackOffsetFrames = -1;
  }
  if (auto* gainReg = registry_->TryGet<octarine::AudioGainRegistry>()) {
    gainReg->active_track_clips.erase(acquired.track);
  }
  // The MIX_Track* lives in AudioTrackCache (keyed by entity), not on the POD sink component.
  track_cache_->Store(entity, acquired.track, acquired.generation);
  AudioSinkComponent sink{};
  sink.lastRatio = pitch;
  cmd_buffer_.AddComponent<AudioSinkComponent>(entity, sink);
}
