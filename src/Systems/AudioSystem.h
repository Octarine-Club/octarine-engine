#pragma once

#include <SDL3/SDL_events.h>
#include <SDL3_mixer/SDL_mixer.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "Audio/AudioTrackCache.h"
#include "Components/AudioSinkComponent.h"
#include "Components/AudioSourceComponent.h"
#include "ECS/CommandBuffer.h"
#include "ECS/Registry.h"
#include "EventBus/EventBus.h"
#include "Events/AudioPlayEvent.h"

enum class AudioBus : std::uint8_t {
  Master = 0,
  Music = 1,
  Sfx = 2,
  Ambience = 3,
  Ui = 4,
  Count = 5,
};

struct AudioStemSpec {
  std::string name;
  std::string asset;
  float gain = 1.0F;
  bool loop = true;
};

struct AudioStemPlayOptions {
  AudioBus bus = AudioBus::Music;
  bool defaultLoop = true;
  float fadeInSec = 0.0F;
};

class AudioSystem {
 public:
  AudioSystem() = default;
  ~AudioSystem();

  AudioSystem(const AudioSystem&) = delete;
  AudioSystem& operator=(const AudioSystem&) = delete;
  AudioSystem(AudioSystem&&) = default;
  AudioSystem& operator=(AudioSystem&&) = default;

  bool Init(Registry* registry, const std::unique_ptr<EventBus>& eventBus);
  void Shutdown();

  [[nodiscard]] MIX_Mixer* Mixer() const { return state_ ? state_->mixer : nullptr; }

  void OnAudioPlay(const AudioPlayEvent& event);
  void operator()(Entity entity, AudioSourceComponent& source);

  // Advances bus volume fades, ducking envelopes, and per-stem gain fades.
  void UpdateMixer(float dt);

  // Multi-bus mixer API (never uses MIX_SetTagGain; bus gain is applied via MIX_Group post-mix
  // scaling + engine-tracked effective gain so spatial attenuation and per-cue gains are preserved).
  [[nodiscard]] static std::optional<AudioBus> ParseBusName(std::string_view name) noexcept;
  [[nodiscard]] static std::string_view BusName(AudioBus bus) noexcept;

  void SetBusVolume(AudioBus bus, float gain);
  [[nodiscard]] float GetBusVolume(AudioBus bus) const noexcept;
  [[nodiscard]] float GetBusDuckGain(AudioBus bus) const noexcept;
  [[nodiscard]] float GetEffectiveBusGain(AudioBus bus) const noexcept;
  [[nodiscard]] float ComputeEffectiveGain(AudioBus bus, float trackGain, float replayGain = 1.0F) const noexcept;

  void FadeBus(AudioBus bus, float targetGain, float durationSec);
  void PauseBus(AudioBus bus);
  void ResumeBus(AudioBus bus);
  void StopBus(AudioBus bus);
  [[nodiscard]] bool IsBusPaused(AudioBus bus) const noexcept;

  void DuckBus(AudioBus bus, float targetGain, float attackSec = 0.05F, float holdSec = 0.2F, float releaseSec = 0.25F);

  // Phase-locked multi-stem music API (starts all stems under MIX_LockMixer).
  bool PlayStems(const std::string& groupName, const std::vector<AudioStemSpec>& stems,
                 const AudioStemPlayOptions& opts = {});
  bool SetStemGain(const std::string& groupName, const std::string& stemName, float targetGain, float fadeSec = 0.0F);
  void StopStems(const std::string& groupName, float fadeSec = 0.0F);
  [[nodiscard]] bool HasStemGroup(const std::string& groupName) const;
  [[nodiscard]] float GetStemGain(const std::string& groupName, const std::string& stemName) const;

  // Audio device hotplug recovery. Returns true when the mixer was recreated after reconnect.
  bool HandleAudioDeviceEvent(const SDL_AudioDeviceEvent& event);
  void OnSceneUnload();
  [[nodiscard]] bool IsDeviceLost() const noexcept { return state_ ? state_->device_lost : false; }
  [[nodiscard]] int DeviceRecoveryCount() const noexcept { return state_ ? state_->device_recovery_count : 0; }

  // Looks up non-destructive manifest ReplayGain linear multiplier for a clip (1.0 when absent).
  [[nodiscard]] float ResolveClipReplayGain(const std::string& clipId) const;

  [[nodiscard]] std::size_t TrackPoolSize() const noexcept { return state_ ? state_->track_pool.size() : 0U; }
  [[nodiscard]] std::size_t PausedTrackCount() const noexcept;

  CommandBuffer& GetCommandBuffer() { return cmd_buffer_; }

 private:
  static constexpr std::size_t kBusCount = static_cast<std::size_t>(AudioBus::Count);

  struct DuckEnvelope {
    float targetGain = 1.0F;
    float attackSec = 0.05F;
    float holdSec = 0.2F;
    float releaseSec = 0.25F;
    float elapsedSec = 0.0F;

    [[nodiscard]] float Evaluate() const noexcept;
    [[nodiscard]] bool IsFinished() const noexcept;
  };

  struct BusState {
    float volume = 1.0F;
    bool fading = false;
    float fadeStart = 1.0F;
    float fadeTarget = 1.0F;
    float fadeDuration = 0.0F;
    float fadeElapsed = 0.0F;
    bool paused = false;
    std::vector<DuckEnvelope> ducks{};
    MIX_Group* group = nullptr;
    std::unique_ptr<std::atomic<float>> groupEffectiveGain{};
  };

  struct TrackSlot {
    MIX_Track* track = nullptr;
    std::uint32_t generation = 0;
    AudioBus bus = AudioBus::Sfx;
    float trackGain = 1.0F;
    float replayGain = 1.0F;
    bool paused = false;
    bool stemOwned = false;
  };

  struct StemTrackState {
    std::string name;
    MIX_Track* track = nullptr;
    std::uint32_t generation = 0;
    float currentGain = 1.0F;
    float startGain = 1.0F;
    float targetGain = 1.0F;
    float fadeDuration = 0.0F;
    float fadeElapsed = 0.0F;
    float replayGain = 1.0F;
    bool fading = false;
  };

  struct StemGroupState {
    AudioBus bus = AudioBus::Music;
    bool stopping = false;
    std::vector<StemTrackState> stems{};
  };

  struct AudioSystemState {
    std::array<BusState, kBusCount> buses{};
    MIX_Mixer* mixer = nullptr;
    std::vector<TrackSlot> track_pool;
    std::unordered_map<std::string, StemGroupState> stem_groups{};
    int track_pool_initial = 16;
    int track_pool_max = 0;
    bool mixer_initialized = false;
    bool device_lost = false;
    int device_recovery_count = 0;

    AudioSystemState() = default;
    AudioSystemState(const AudioSystemState&) = delete;
    AudioSystemState& operator=(const AudioSystemState&) = delete;
    AudioSystemState(AudioSystemState&&) = delete;
    AudioSystemState& operator=(AudioSystemState&&) = delete;

    void StopIfMatchingGeneration(const AudioTrackCache::Entry& entry);
    void DestroyMixerResources();
    ~AudioSystemState();
  };

  struct Acquired {
    MIX_Track* track = nullptr;
    std::uint32_t generation = 0;
    TrackSlot* slot = nullptr;
  };

  Acquired AcquireTrack(AudioBus bus);
  void AssignTrackToBus(TrackSlot& slot, AudioBus bus) const;
  void SyncBusGroupGains() const;
  [[nodiscard]] bool IsBusEffectivelyPaused(AudioBus bus) const noexcept;
  [[nodiscard]] bool IsTrackPausedInSlot(const MIX_Track* track) const noexcept;
  [[nodiscard]] bool IsTrackLiveOrPaused(MIX_Track* track) const noexcept;
  [[nodiscard]] AudioBus ResolveSourceBus(const std::string& clipId) const;
  void CreateBusGroupsAndPool();
  bool RecoverAudioDevice();
  void ReleaseStemGroupTracks(const StemGroupState& group);
  void StopStemGroupsOnBus(AudioBus bus);
  void StopPoolTracksOnBus(AudioBus bus);
  [[nodiscard]] bool PopulateStemGroupTracks(const std::string& groupName, const std::vector<AudioStemSpec>& stems,
                                             const std::vector<MIX_Audio*>& clips, AudioBus resolvedBus,
                                             float fadeInSec, StemGroupState& group);
  [[nodiscard]] bool StartStemGroupLocked(StemGroupState& group, const std::vector<AudioStemSpec>& stems,
                                          bool busPaused);
  void MarkStemGroupTracksPaused(const StemGroupState& group);
  void UpdateBusFadesAndDucks(float dt);
  bool AdvanceStemGroupFades(StemGroupState& group, float dt);
  void UpdateStemFades(float dt);

  void SpawnSinkForSource(Entity entity, AudioSourceComponent& source);
  void HandleStopRequest(Entity entity, AudioSourceComponent& source);
  [[nodiscard]] bool SinkOwnsTrack(const AudioTrackCache::Entry& entry) const;

  Registry* registry_ = nullptr;
  std::shared_ptr<AudioSystemState> state_;
  CommandBuffer cmd_buffer_;
  EventBus::SubscriptionHandle audio_subscription_;
  AudioTrackCache* track_cache_ = nullptr;
};
