#include <SDL3/SDL.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <glm/glm.hpp>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "AssetManager/AssetManager.h"
#include "Audio/AudioGainRegistry.h"
#include "Audio/AudioTrackCache.h"
#include "Components/AudioActiveTag.h"
#include "Components/AudioListenerComponent.h"
#include "Components/AudioSinkComponent.h"
#include "Components/AudioSourceComponent.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/RigidBodyComponent.h"
#include "ECS/Context.h"
#include "ECS/Registry.h"
#include "Events/AudioPlayEvent.h"
#include "Game/GameConfig.h"
#include "Systems/AudioCullingSystem.h"
#include "Systems/AudioSystem.h"
#include "Systems/DopplerSystem.h"
#include "Systems/SpatialAudioSystem.h"
#include "Systems/UpdateListenerTransformSystem.h"
#include "TestHarness.h"

using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

void TestUpdateListenerTransformSystem() {
  Registry registry;
  registry.Set<AudioListenerCache>(AudioListenerCache{});

  UpdateListenerTransformSystem listenerSystem;
  ContextFacade ctx(&registry, 0.016f, nullptr, nullptr);

  // No listener entity yet
  listenerSystem(ctx);
  auto& cache1 = registry.Get<AudioListenerCache>();
  Check(!cache1.valid, "cache is invalid when no listener entity exists");

  // Create listener entity
  Entity listenerEntity = registry.CreateEntity();
  registry.AddComponent(listenerEntity, GlobalTransformComponent{glm::vec2(150.0f, 300.0f), glm::vec2(1.0f), 0.0f});
  AudioListenerComponent listenerComp;
  listenerComp.maxDistance = 500.0f;
  listenerComp.rolloff = 1.5f;
  listenerComp.dopplerFactor = 1.0f;
  listenerComp.speedOfSound = 340.0f;
  registry.AddComponent(listenerEntity, listenerComp);
  registry.AddComponent(listenerEntity, RigidBodyComponent{glm::vec2(10.0f, -5.0f)});

  listenerSystem(ctx);
  auto& cache2 = registry.Get<AudioListenerCache>();
  Check(cache2.valid, "cache is valid after listener registered");
  CheckEq(cache2.position.x, 150.0f, "cache position.x matches listener transform");
  CheckEq(cache2.position.y, 300.0f, "cache position.y matches listener transform");
  CheckEq(cache2.velocity.x, 10.0f, "cache velocity.x matches listener rigidbody");
  CheckEq(cache2.velocity.y, -5.0f, "cache velocity.y matches listener rigidbody");
  CheckEq(cache2.right.x, 1.0f, "cache right vector is unit-x");
  CheckEq(cache2.forward.y, 1.0f, "cache forward vector is unit-y");
}

void TestSpatialAudioMath() {
  // Attenuation:
  // minDist = 50, maxDist = 200, rolloff = 1.0
  const float attenClose = SpatialAudioSystem::ComputeAttenuation(20.0f, 50.0f, 200.0f, 1.0f);
  CheckEq(attenClose, 1.0f, "distance <= minDist has full attenuation (1.0)");

  const float attenFar = SpatialAudioSystem::ComputeAttenuation(250.0f, 50.0f, 200.0f, 1.0f);
  CheckEq(attenFar, 0.0f, "distance >= maxDist is completely attenuated (0.0)");

  // Mid distance: distance = 125 (t = 0.5), rolloff = 1.0 -> 1 / (1 + 0.5) = 1 / 1.5 = 0.6667
  const float attenMid = SpatialAudioSystem::ComputeAttenuation(125.0f, 50.0f, 200.0f, 1.0f);
  Check(std::abs(attenMid - (1.0f / 1.5f)) < 1e-4f, "midpoint attenuation matches inverse curve");

  // Pan:
  // Listener right = (1, 0)
  const glm::vec2 listenerRight(1.0f, 0.0f);

  // Directly to the right
  const float panRight = SpatialAudioSystem::ComputePan(glm::vec2(100.0f, 0.0f), listenerRight);
  CheckEq(panRight, 1.0f, "emitter to the right produces pan = 1.0");

  // Directly to the left
  const float panLeft = SpatialAudioSystem::ComputePan(glm::vec2(-100.0f, 0.0f), listenerRight);
  CheckEq(panLeft, -1.0f, "emitter to the left produces pan = -1.0");

  // Directly ahead (rel = 0, 100)
  const float panCenter = SpatialAudioSystem::ComputePan(glm::vec2(0.0f, 100.0f), listenerRight);
  CheckEq(panCenter, 0.0f, "emitter directly in front produces center pan = 0.0");

  // Coincident (distance = 0)
  const float panCoincident = SpatialAudioSystem::ComputePan(glm::vec2(0.0f, 0.0f), listenerRight);
  CheckEq(panCoincident, 0.0f, "coincident emitter produces center pan = 0.0");
}

void TestAudioCullingSystem() {
  Registry registry;
  GameConfig config;
  config.GetEngineOptions().audioListenerRadius = 200.0f;
  registry.Set<GameConfig>(config);

  AudioListenerCache listenerCache;
  listenerCache.valid = true;
  listenerCache.position = glm::vec2(0.0f, 0.0f);
  registry.Set<AudioListenerCache>(listenerCache);
  registry.Set<AudioTrackCache>(AudioTrackCache{});

  AudioCullingSystem cullingSystem;
  ContextFacade ctx(&registry, 0.016f, nullptr, nullptr);

  // Emitter 1 inside radius (distance 100 <= 200)
  Entity e1 = registry.CreateEntity();
  GlobalTransformComponent t1{glm::vec2(100.0f, 0.0f), glm::vec2(1.0f), 0.0f};
  AudioSourceComponent s1;
  s1.spatial = true;
  registry.AddComponent(e1, t1);
  registry.AddComponent(e1, s1);

  // Emitter 2 outside radius (distance 300 > 200)
  Entity e2 = registry.CreateEntity();
  GlobalTransformComponent t2{glm::vec2(300.0f, 0.0f), glm::vec2(1.0f), 0.0f};
  AudioSourceComponent s2;
  s2.spatial = true;
  registry.AddComponent(e2, t2);
  registry.AddComponent(e2, s2);

  cullingSystem(ctx, e1, t1, s1);
  cullingSystem(ctx, e2, t2, s2);

  cullingSystem.GetCommandBuffer().Playback(&registry);

  Check(registry.HasTag<AudioActiveTag>(e1), "e1 inside radius gained AudioActiveTag");
  Check(!registry.HasTag<AudioActiveTag>(e2), "e2 outside radius did NOT gain AudioActiveTag");

  // Now move e1 outside radius
  t1.position = glm::vec2(500.0f, 0.0f);
  cullingSystem(ctx, e1, t1, s1);
  cullingSystem.GetCommandBuffer().Playback(&registry);

  Check(!registry.HasTag<AudioActiveTag>(e1), "e1 moved outside radius lost AudioActiveTag");
  registry.ValidateInvariants();
}

void TestDopplerPhysics() {
  AudioListenerCache cache;
  cache.valid = true;
  cache.position = glm::vec2(0.0f, 0.0f);
  cache.velocity = glm::vec2(0.0f, 0.0f);
  cache.speedOfSound = 340.0f;
  cache.dopplerFactor = 1.0f;

  AudioSourceComponent source;
  source.doppler = true;

  GlobalTransformComponent transform{glm::vec2(100.0f, 0.0f), glm::vec2(1.0f), 0.0f};

  // 1. Stationary emitter, stationary listener -> ratio = 1.0
  RigidBodyComponent rbStationary{glm::vec2(0.0f, 0.0f)};
  float ratioStationary = DopplerSystem::ComputeRatio(transform, rbStationary, source, cache);
  CheckEq(ratioStationary, 1.0f, "Stationary source and listener has ratio 1.0");

  // 2. Approaching emitter: emitter at x=100 moves left towards listener at x=0 (vx = -34)
  // Observer hears HIGHER frequency -> ratio > 1.0
  RigidBodyComponent rbApproaching{glm::vec2(-34.0f, 0.0f)};
  float ratioApproaching = DopplerSystem::ComputeRatio(transform, rbApproaching, source, cache);
  Check(ratioApproaching > 1.0f,
        "Approaching emitter produces ratio > 1.0 (got " + std::to_string(ratioApproaching) + ")");

  // 3. Receding emitter: emitter at x=100 moves right away from listener at x=0 (vx = +34)
  // Observer hears LOWER frequency -> ratio < 1.0
  RigidBodyComponent rbReceding{glm::vec2(34.0f, 0.0f)};
  float ratioReceding = DopplerSystem::ComputeRatio(transform, rbReceding, source, cache);
  Check(ratioReceding < 1.0f, "Receding emitter produces ratio < 1.0 (got " + std::to_string(ratioReceding) + ")");

  // 4. Approaching listener: listener moves right towards emitter (vl = +34)
  cache.velocity = glm::vec2(34.0f, 0.0f);
  float ratioListenerApproaching = DopplerSystem::ComputeRatio(transform, rbStationary, source, cache);
  Check(ratioListenerApproaching > 1.0f,
        "Approaching listener produces ratio > 1.0 (got " + std::to_string(ratioListenerApproaching) + ")");

  // 5. Doppler disabled -> ratio = 1.0 regardless of motion
  source.doppler = false;
  float ratioDisabled = DopplerSystem::ComputeRatio(transform, rbApproaching, source, cache);
  CheckEq(ratioDisabled, 1.0f, "Disabled doppler always produces ratio 1.0");
}

void TestAudioTrackCacheGenerationAndVoiceLimits() {
  Registry registry;
  AudioTrackCache trackCache;

  const Entity gen0 = registry.CreateEntity();
  auto* trackA = reinterpret_cast<MIX_Track*>(static_cast<std::uintptr_t>(0xCAFE));
  auto* trackB = reinterpret_cast<MIX_Track*>(static_cast<std::uintptr_t>(0xBEEF));
  trackCache.Store(gen0, trackA, 1U);
  Check(trackCache.Track(gen0) == trackA, "AudioTrackCache finds track stored for generation-0 entity");

  registry.BlamEntity(gen0);
  const Entity gen1 = registry.CreateEntity();
  CheckEq(gen0.GetId(), gen1.GetId(), "Recycled entity reuses 32-bit slot index");
  Check(gen0.GetGeneration() != gen1.GetGeneration(), "Recycled entity increments generation");
  Check(trackCache.Lookup(gen1) == nullptr,
        "AudioTrackCache does not alias stale generation-0 entry onto generation-1");

  trackCache.Store(gen1, trackB, 2U);
  Check(trackCache.Track(gen1) == trackB, "AudioTrackCache stores generation-1 entry independently");
  Check(trackCache.Track(gen0) == trackA, "Generation-0 and generation-1 keys remain distinct in AudioTrackCache");
  trackCache.Forget(gen0);
  Check(trackCache.Track(gen1) == trackB, "Forgetting stale generation-0 entity preserves live generation-1 track");

  octarine::AudioGainRegistry gainReg;
  gainReg.clip_limits["sfx_laser"] = octarine::AudioClipLimit{2, 0.10F};
  constexpr std::uint64_t kT0 = 1'000'000'000ULL;
  Check(!gainReg.ShouldThrottleClip("sfx_laser", kT0, 0), "First voice allowed when under cap and no prior play");
  gainReg.RecordClipPlayed(trackA, "sfx_laser", kT0);
  Check(gainReg.ShouldThrottleClip("sfx_laser", kT0 + 40'000'000ULL, 1),
        "Second voice within minIntervalSec cooldown is throttled");
  Check(!gainReg.ShouldThrottleClip("sfx_laser", kT0 + 150'000'000ULL, 1),
        "Second voice after minIntervalSec cooldown is allowed");
  gainReg.RecordClipPlayed(trackB, "sfx_laser", kT0 + 150'000'000ULL);
  Check(gainReg.ShouldThrottleClip("sfx_laser", kT0 + 300'000'000ULL, 2),
        "Third concurrent voice at maxVoices cap is throttled");

  gainReg.default_max_voices = 1;
  gainReg.default_min_interval_sec = 0.0F;
  Check(!gainReg.ShouldThrottleClip("unconfigured_clip", kT0 + 500'000'000ULL, 0),
        "Wildcard default limit allows 1st active voice");
  Check(gainReg.ShouldThrottleClip("unconfigured_clip", kT0 + 500'000'000ULL, 1),
        "Wildcard default limit throttles 2nd active voice");
}

void TestAudioPlayEventPitchAndTrackPruning() {
  const AudioPlayEvent evDefault("sfx_hit", 0.7F);
  Check(std::abs(evDefault.pitch - 1.0F) < 1e-6F, "AudioPlayEvent default pitch is 1.0F");

  const AudioPlayEvent evCustom("sfx_pickup", 0.8F, true, 1.498F);
  Check(std::abs(evCustom.pitch - 1.498F) < 1e-6F, "AudioPlayEvent preserves custom pitch");
  Check(evCustom.applyMasterSfxVolume, "AudioPlayEvent preserves applyMasterSfxVolume");

  Registry registry;
  AudioTrackCache trackCache;
  int stoppedCalls = 0;
  MIX_Track* stoppedTrack = nullptr;
  std::uint32_t stoppedGen = 0;
  trackCache.SetStopCallback([&](const AudioTrackCache::Entry& entry) {
    ++stoppedCalls;
    stoppedTrack = entry.track;
    stoppedGen = entry.generation;
  });

  auto* trackA = reinterpret_cast<MIX_Track*>(static_cast<std::uintptr_t>(0x1111));
  auto* trackB = reinterpret_cast<MIX_Track*>(static_cast<std::uintptr_t>(0x2222));
  auto* trackC = reinterpret_cast<MIX_Track*>(static_cast<std::uintptr_t>(0x3333));

  const Entity aliveEmitter = registry.CreateEntity();
  registry.AddComponent(aliveEmitter, AudioSourceComponent("bgm_gameplay", 0.75F, 1.0F, true));
  trackCache.Store(aliveEmitter, trackA, 1U);

  const Entity blammedEmitter = registry.CreateEntity();
  registry.AddComponent(blammedEmitter, AudioSourceComponent("bgm_level", 0.75F, 1.0F, true));
  trackCache.Store(blammedEmitter, trackB, 7U);

  const Entity strippedEmitter = registry.CreateEntity();
  registry.AddComponent(strippedEmitter, AudioSourceComponent("sfx_loop", 0.5F, 1.0F, true));
  trackCache.Store(strippedEmitter, trackC, 9U);

  trackCache.PruneDeadEntities(registry);
  CheckEq(stoppedCalls, 0, "PruneDeadEntities leaves live AudioSourceComponent entities untouched");
  Check(trackCache.Track(aliveEmitter) == trackA, "Live emitter track remains cached");

  registry.BlamEntity(blammedEmitter);
  trackCache.PruneDeadEntities(registry);
  CheckEq(stoppedCalls, 1, "PruneDeadEntities stops track when emitter entity is blammed");
  Check(stoppedTrack == trackB && stoppedGen == 7U, "PruneDeadEntities passes exact track and generation");
  Check(trackCache.Lookup(blammedEmitter) == nullptr, "PruneDeadEntities forgets blammed emitter");
  Check(trackCache.Track(aliveEmitter) == trackA, "Live emitter remains cached after sibling blam");

  registry.RemoveComponent<AudioSourceComponent>(strippedEmitter);
  trackCache.PruneDeadEntities(registry);
  CheckEq(stoppedCalls, 2, "PruneDeadEntities stops track when AudioSourceComponent is removed");
  Check(stoppedTrack == trackC && stoppedGen == 9U, "Removed component stops exact track");
  registry.ValidateInvariants();

  // AudioSourceComponent::stopRequested clears flag, marks sink finished, and honors despawnOnFinish.
  AudioSystem audioSystem;
  Registry sysReg;
  GameConfig cfg;
  cfg.GetEngineOptions().audioEnabled = true;
  sysReg.Set<GameConfig>(cfg);
  sysReg.Set<AudioTrackCache>(AudioTrackCache{});
  auto bus = std::make_unique<EventBus>();
  const bool audioReady = SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy") && audioSystem.Init(&sysReg, bus);
  Check(audioReady, "AudioSystem initializes with dummy SDL audio driver");
  if (audioReady) {
    const Entity stopEnt = sysReg.CreateEntity();
    AudioSourceComponent src("bgm_boss", 0.8F, 1.0F, true, true, true);
    src.stopRequested = true;
    sysReg.AddComponent(stopEnt, src);
    AudioSinkComponent sink;
    sink.finished = false;
    sysReg.AddComponent(stopEnt, sink);

    audioSystem(stopEnt, sysReg.GetComponent<AudioSourceComponent>(stopEnt));
    Check(!sysReg.GetComponent<AudioSourceComponent>(stopEnt).stopRequested,
          "AudioSystem clears stopRequested once handled");
    Check(sysReg.GetComponent<AudioSinkComponent>(stopEnt).finished,
          "AudioSystem marks sink finished when stopRequested is true");
    audioSystem.GetCommandBuffer().Playback(&sysReg);
    sysReg.Update(0.0F);
    Check(!sysReg.IsAlive(stopEnt), "AudioSystem honors despawnOnFinish on stopRequested");

    // Pre-sink stopRequested clears playOnSpawn so the next frame does not start playback.
    const Entity preSinkEnt = sysReg.CreateEntity();
    AudioSourceComponent preSrc("bgm_boss", 0.8F, 1.0F, true, true, false);
    preSrc.stopRequested = true;
    sysReg.AddComponent(preSinkEnt, preSrc);
    audioSystem(preSinkEnt, sysReg.GetComponent<AudioSourceComponent>(preSinkEnt));
    Check(!sysReg.GetComponent<AudioSourceComponent>(preSinkEnt).stopRequested, "Pre-sink stopRequested clears flag");
    Check(!sysReg.GetComponent<AudioSourceComponent>(preSinkEnt).playOnSpawn,
          "Pre-sink stopRequested cancels playOnSpawn");
    audioSystem(preSinkEnt, sysReg.GetComponent<AudioSourceComponent>(preSinkEnt));
    audioSystem.GetCommandBuffer().Playback(&sysReg);
    Check(!sysReg.HasComponent<AudioSinkComponent>(preSinkEnt),
          "Cancelled pre-sink emitter does not spawn an AudioSinkComponent on subsequent frame");

    // stopRequested must remain deterministic even when audioEnabled == false (headless/muted).
    sysReg.Get<GameConfig>().GetEngineOptions().audioEnabled = false;
    const Entity mutedStopEnt = sysReg.CreateEntity();
    AudioSourceComponent mutedSrc("bgm_muted", 0.8F, 1.0F, true, true, true);
    mutedSrc.stopRequested = true;
    sysReg.AddComponent(mutedStopEnt, mutedSrc);
    audioSystem(mutedStopEnt, sysReg.GetComponent<AudioSourceComponent>(mutedStopEnt));
    Check(!sysReg.GetComponent<AudioSourceComponent>(mutedStopEnt).stopRequested,
          "Muted/headless AudioSystem still clears stopRequested");
    audioSystem.GetCommandBuffer().Playback(&sysReg);
    sysReg.Update(0.0F);
    Check(!sysReg.IsAlive(mutedStopEnt), "Muted/headless AudioSystem still honors despawnOnFinish on stopRequested");

    // DopplerSystem preserves source.pitch when doppler is off, composes it when on, and guards NaN.
    AudioListenerCache lCache{};
    lCache.valid = true;
    lCache.position = {0.0f, 0.0f};
    lCache.velocity = {0.0f, 0.0f};
    lCache.speedOfSound = 343.0f;
    lCache.dopplerFactor = 1.0f;
    GlobalTransformComponent tf{};
    tf.position = {100.0f, 0.0f};
    RigidBodyComponent rb{};
    rb.velocity = {-171.5f, 0.0f};  // Approaching at 0.5*c -> 2.0x doppler shift
    AudioSourceComponent pitchedSrc("sfx_engine", 1.0F, 1.5F, true, true, false, false, 50.0F, 1000.0F, false);
    Check(std::abs(DopplerSystem::ComputeRatio(tf, rb, pitchedSrc, lCache) - 1.5F) < 1e-4F,
          "DopplerSystem preserves source.pitch when doppler is disabled");
    pitchedSrc.doppler = true;
    Check(std::abs(DopplerSystem::ComputeRatio(tf, rb, pitchedSrc, lCache) - 3.0F) < 1e-4F,
          "DopplerSystem composes source.pitch (1.5) with Doppler ratio (2.0 -> 3.0)");
    pitchedSrc.pitch = std::numeric_limits<float>::quiet_NaN();
    pitchedSrc.doppler = false;
    Check(std::abs(DopplerSystem::ComputeRatio(tf, rb, pitchedSrc, lCache) - 1.0F) < 1e-4F,
          "DopplerSystem falls back to 1.0 on NaN source.pitch");

    sysReg.ValidateInvariants();
    audioSystem.Shutdown();
  }

  // Live dummy-driver playback with a synthetic WAV clip exercises pitch sync, active sink stop,
  // AudioGainRegistry voice counting/pruning, and AudioTrackCache stop callback generation matching.
  {
    const auto tempDir = std::filesystem::temp_directory_path() / "octarine_audio_dummy_wav_test";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);
    const auto wavPath = tempDir / "silence.wav";
    {
      constexpr std::uint32_t sampleRate = 22050;
      constexpr std::uint32_t numSamples = sampleRate / 2;  // 0.5s
      constexpr std::uint32_t dataBytes = numSamples * 2;
      constexpr std::uint32_t riffSize = 36 + dataBytes;
      std::ofstream out(wavPath, std::ios::binary);
      auto writeU16 = [&](std::uint16_t v) { out.write(reinterpret_cast<const char*>(&v), 2); };
      auto writeU32 = [&](std::uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); };
      out.write("RIFF", 4);
      writeU32(riffSize);
      out.write("WAVEfmt ", 8);
      writeU32(16);
      writeU16(1);  // PCM
      writeU16(1);  // mono
      writeU32(sampleRate);
      writeU32(sampleRate * 2);
      writeU16(2);
      writeU16(16);
      out.write("data", 4);
      writeU32(dataBytes);
      std::vector<char> pcm(dataBytes, 0);
      out.write(pcm.data(), static_cast<std::streamsize>(pcm.size()));
    }

    AudioSystem liveAudio;
    Registry liveReg;
    GameConfig liveCfg;
    liveCfg.GetEngineOptions().audioEnabled = true;
    liveReg.Set<GameConfig>(liveCfg);
    liveReg.Set<AssetManager>(AssetManager{});
    liveReg.Set<AudioTrackCache>(AudioTrackCache{});
    liveReg.Set<octarine::AudioGainRegistry>(octarine::AudioGainRegistry{});
    auto liveBus = std::make_unique<EventBus>();
    const bool liveReady = SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy") && liveAudio.Init(&liveReg, liveBus);
    Check(liveReady, "live dummy AudioSystem initializes");
    if (liveReady) {
      liveReg.Get<AssetManager>().AddAudioClip(liveAudio.Mixer(), "sfx_silence", wavPath.string());
      Check(liveReg.Get<AssetManager>().GetAudioClip("sfx_silence") != nullptr, "synthetic WAV loaded");

      // Fire-and-forget event with custom pitch and AudioGainRegistry voice tracking.
      liveAudio.OnAudioPlay(AudioPlayEvent("sfx_silence", 0.75F, false, 1.25F));
      liveAudio.OnAudioPlay(AudioPlayEvent("sfx_silence", 0.5F, false, std::numeric_limits<float>::quiet_NaN()));

      // Looping entity source: spawn sink, update pitch/volume while playing, then stopRequested.
      const Entity loopEnt = liveReg.CreateEntity();
      liveReg.AddComponent(loopEnt, AudioSourceComponent("sfx_silence", 0.6F, 1.1F, true, true, false));
      liveAudio(loopEnt, liveReg.GetComponent<AudioSourceComponent>(loopEnt));
      liveAudio.GetCommandBuffer().Playback(&liveReg);
      Check(liveReg.HasComponent<AudioSinkComponent>(loopEnt), "looping source spawns AudioSinkComponent");

      // Second tick updates playing track gain and pitch (SyncPlayingTrackParams).
      auto& loopSrc = liveReg.GetComponent<AudioSourceComponent>(loopEnt);
      loopSrc.pitch = 1.5F;
      loopSrc.volume = 0.8F;
      liveAudio(loopEnt, loopSrc);

      // Stop via stopRequested on active owned sink.
      loopSrc.stopRequested = true;
      liveAudio(loopEnt, loopSrc);
      Check(liveReg.GetComponent<AudioSinkComponent>(loopEnt).finished, "active sink marked finished on stopRequested");

      // Second looping emitter blammed while cached -> PruneDeadEntities invokes StopIfMatchingGeneration.
      const Entity blamEnt = liveReg.CreateEntity();
      liveReg.AddComponent(blamEnt, AudioSourceComponent("sfx_silence", 0.5F, 1.0F, true, true, false));
      liveAudio(blamEnt, liveReg.GetComponent<AudioSourceComponent>(blamEnt));
      liveAudio.GetCommandBuffer().Playback(&liveReg);
      liveReg.BlamEntity(blamEnt);
      liveReg.Get<AudioTrackCache>().PruneDeadEntities(liveReg);
      Check(liveReg.Get<AudioTrackCache>().Lookup(blamEnt) == nullptr,
            "PruneDeadEntities stops and forgets blammed live emitter");

      liveAudio.Shutdown();
    }
    std::filesystem::remove_all(tempDir, ec);
  }
}

void TestAudioDriversEnumerated() {
  const int numDrivers = SDL_GetNumAudioDrivers();
  Check(numDrivers > 0, "SDL3 enumerates at least one audio driver");

#if defined(__linux__) && !defined(__ANDROID__)
  bool hasAlsa = false;
  bool hasPipewire = false;
  for (int i = 0; i < numDrivers; ++i) {
    const char* name = SDL_GetAudioDriver(i);
    if (name == nullptr) {
      continue;
    }
    const std::string_view driver(name);
    if (driver == "alsa") {
      hasAlsa = true;
    } else if (driver == "pipewire") {
      hasPipewire = true;
    }
  }
  Check(hasAlsa, "Linux SDL3 build enumerates the dynamic ALSA audio driver");
  Check(hasPipewire, "Linux SDL3 build enumerates the dynamic PipeWire audio driver");
#endif
}

}  // namespace

OCTARINE_TEST_SUITE(AudioSystemsTest) {
  TestAudioDriversEnumerated();
  TestUpdateListenerTransformSystem();
  TestSpatialAudioMath();
  TestAudioCullingSystem();
  TestDopplerPhysics();
  TestAudioTrackCacheGenerationAndVoiceLimits();
  TestAudioPlayEventPitchAndTrackPruning();
  return octarine::test::ReportSummary("OctarineAudioSystemsTest");
}
