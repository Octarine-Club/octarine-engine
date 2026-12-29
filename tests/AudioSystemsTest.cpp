#include <SDL3/SDL.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <glm/glm.hpp>
#include <limits>
#include <numbers>
#include <sol/sol.hpp>
#include <string>
#include <string_view>
#include <vector>

#include "AssetManager/AssetCatalog.h"
#include "AssetManager/AssetManager.h"
#include "AssetManager/AudioNormalizer.h"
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
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/Modules/AudioModuleLuaBinding.h"
#include "Systems/AudioCullingSystem.h"
#include "Systems/AudioSystem.h"
#include "Systems/DopplerSystem.h"
#include "Systems/SpatialAudioSystem.h"
#include "Systems/UpdateListenerTransformSystem.h"
#include "TestHarness.h"

using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

struct alignas(std::max_align_t) DummyTrackSlot {
  std::byte storage{};
};

MIX_Track* AsDummyTrack(DummyTrackSlot& slot) noexcept { return reinterpret_cast<MIX_Track*>(&slot); }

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
  DummyTrackSlot dummyTrackA{};
  DummyTrackSlot dummyTrackB{};
  MIX_Track* trackA = AsDummyTrack(dummyTrackA);
  MIX_Track* trackB = AsDummyTrack(dummyTrackB);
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

  DummyTrackSlot dummyTrackA{};
  DummyTrackSlot dummyTrackB{};
  DummyTrackSlot dummyTrackC{};
  MIX_Track* trackA = AsDummyTrack(dummyTrackA);
  MIX_Track* trackB = AsDummyTrack(dummyTrackB);
  MIX_Track* trackC = AsDummyTrack(dummyTrackC);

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

void WriteSyntheticSineWav(const std::filesystem::path& wavPath, const std::uint32_t sampleRate,
                           const float durationSec, const double amplitude) {
  const auto numSamples = static_cast<std::uint32_t>(static_cast<double>(sampleRate) * durationSec);
  const std::uint32_t dataBytes = numSamples * sizeof(std::int16_t);
  const std::uint32_t riffSize = 36U + dataBytes;
  std::ofstream out(wavPath, std::ios::binary | std::ios::trunc);
  auto writeU16 = [&](const std::uint16_t v) { out.write(reinterpret_cast<const char*>(&v), 2); };
  auto writeU32 = [&](const std::uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); };
  out.write("RIFF", 4);
  writeU32(riffSize);
  out.write("WAVEfmt ", 8);
  writeU32(16U);
  writeU16(1U);  // PCM
  writeU16(1U);  // mono
  writeU32(sampleRate);
  writeU32(sampleRate * 2U);
  writeU16(2U);
  writeU16(16U);
  out.write("data", 4);
  writeU32(dataBytes);
  for (std::uint32_t i = 0; i < numSamples; ++i) {
    const double t = static_cast<double>(i) / static_cast<double>(sampleRate);
    const double v = amplitude * std::sin(2.0 * std::numbers::pi * 1000.0 * t);
    const auto s = static_cast<std::int16_t>(std::lrint(std::clamp(v, -1.0, 1.0) * 32767.0));
    out.write(reinterpret_cast<const char*>(&s), 2);
  }
}

std::vector<std::uint8_t> DecodeBase64(const std::string_view input) {
  auto val = [](const unsigned char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  std::vector<std::uint8_t> out;
  out.reserve((input.size() * 3U) / 4U);
  std::uint32_t acc = 0U;
  int bits = -8;
  for (const char ch : input) {
    const int d = val(static_cast<unsigned char>(ch));
    if (d < 0) continue;
    acc = (acc << 6U) | static_cast<std::uint32_t>(d);
    bits += 6;
    if (bits >= 0) {
      out.push_back(static_cast<std::uint8_t>((acc >> static_cast<unsigned int>(bits)) & 0xFFU));
      bits -= 8;
    }
  }
  return out;
}

// Synthetic 0.55s 16kHz stereo 1kHz sine wave (-20 dB) encoded as Ogg Vorbis.
constexpr std::string_view kSyntheticOggSineB64 =
    "T2dnUwACAAAAAAAAAAAJCDP2AAAAAPZV8yoBHgF2b3JiaXMAAAAAAkSsAAAAAAAAAAAAAAAAAAC7AU9nZ1MAAAAAAAAAAAAA"
    "CQgz9gEAAAAWQu+WDj3///////////////+7A3ZvcmJpcw0AAABMYXZmNjMuMTYuMTAwAQAAABwAAABlbmNvZGVyPUxhdmM2"
    "My4yNC4xMDAgdm9yYmlzAQV2b3JiaXMcQkNWAgAQAACEdJpZqgEizECGgdCQlQAAAgAAYIQiDDEgNGQlAAAQAAAghpKDaEJr"
    "zjfnOGiWg6ZSbE4HJ1JtnuSmYm7OOeecc7I5Z4xzzjmnKGcWg2ZCa845JzFoloJmQmvOOedJbB60pkprzjlnnHM6GGeEcc45"
    "p0lrHqRmY23OOWdBa5qj5lJszjknUm6e1OZSbc4555xzzjnnnHPOOad6cToH54Rzzjknam+u5SZ0cc4555NxujcnhHPOOeec"
    "c84555xzzjknCA1ZCQAAAQAQhGFjGHcKgvQ5GohRhJiGTHrQPTpMgsYgp5B6NDoaKaUOQkllnJTSCUJDVgIAgAAAEEJIIYUU"
    "UkghhRRSSCGFGGKIIYaccsopqKCSSiqqKKPMMssss8wyyyyzDjvrrMMOQwwxxNBKK7HUVFuNNdaae8655iCtldZaa62UUkop"
    "pZSC0JCVAAAIAACBkEEGGWQUUkghhRhiyimnnIIKKiA0ZCUAAAYAwCFnoIEGGmiggQYaaKBxxhmIIIIIIqikkkw6Cim12GrM"
    "Mddegw46955777n4HIRSSimllFJKKaWUUkopJQgNWQkAgAAAAAghhBBSSCGFFFKKMcYccw46CSUEQkNWAgBgAAAMMcQYZJBB"
    "SCGFGGKKKccccww6CCGUUlJooYVcaoglllZaiaWlmGqLsdZYc+0x1t5777333nvvvffee86B0JCVAEAEAACDDCKIIIKMMQYh"
    "BISGrAQAQAAAEGKIMcYghBBSiCGnnIJMMumko5ACoSErAQAnAACEEUckcQQSZ6CBCCqpIKPMQiyxtdZaa6211lprrbXWWmut"
    "tdZaa6211lprrbXWWmstEBqyEgCIAABgkEEGGUQQQQQZZIDQkJUAAAgAACOMQAQZpRRjjjnmGHTQQScdhRZaIDRkJQDgBABA"
    "IKGIMswwBBFVVFFGFVUUUkcppZRSSimllFJKKaWUUkoppZRSSimllFJKKaVUSimlBEJDVgIAZAAAkKKUUiktRYIipRikGEtG"
    "FXNQWoqocgxSzalSziDmJJaIMYSUk1Qy5hRCDELqHHVMKQYtlRhCxhik2HJLoXMOCA1ZIQCEZgA4HAeQLAuQLAsAAAAAAAAA"
    "JE0DNM8DLM0DAAAAAAAAAEnTAMvTAM3zAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAACQNA3QPA/QPA8AAAAAAAAANM8DPE8EPFEEAAAAAAAAAMvzAE30AE8UAQAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAACQNA3QPA/QPA8AAAAAAAAA"
    "LM8DPFEENE8EAAAAAAAAAMvzAE8UAU/0AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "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";

void TestMultiBusMixerAndSpatialPreservation() {
  const auto tempDir = std::filesystem::temp_directory_path() / "octarine_multibus_test";
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  std::filesystem::create_directories(tempDir, ec);
  const auto wavPath = tempDir / "tone.wav";
  WriteSyntheticSineWav(wavPath, 22050, 0.5F, 0.25);

  AudioSystem audio;
  Registry reg;
  GameConfig cfg;
  cfg.GetEngineOptions().audioEnabled = true;
  reg.Set<GameConfig>(cfg);
  reg.Set<AssetManager>(AssetManager{});
  reg.Set<AudioTrackCache>(AudioTrackCache{});
  reg.Set<AudioListenerCache>(AudioListenerCache{});
  reg.Set<octarine::AudioGainRegistry>(octarine::AudioGainRegistry{});
  auto bus = std::make_unique<EventBus>();

  const bool ready = SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy") && audio.Init(&reg, bus);
  Check(ready, "Multi-bus AudioSystem initializes on dummy driver");
  if (ready) {
    reg.Get<AssetManager>().AddAudioClip(audio.Mixer(), "sfx_spatial", wavPath.string());

    // Spawn a spatial emitter at distance 125 (min=50, max=200, rolloff=1.0 -> atten = 2/3).
    auto& listener = reg.Get<AudioListenerCache>();
    listener.valid = true;
    listener.position = {0.0F, 0.0F};
    listener.right = {1.0F, 0.0F};
    listener.rolloff = 1.0F;

    const Entity emitter = reg.CreateEntity();
    reg.AddComponent(emitter, GlobalTransformComponent{glm::vec2(125.0F, 0.0F), glm::vec2(1.0F), 0.0F});
    AudioSourceComponent src("sfx_spatial", 0.9F, 1.0F, true, true, false, true, 50.0F, 200.0F, false);
    reg.AddComponent(emitter, src);
    reg.AddTag<AudioActiveTag>(emitter);

    audio(emitter, reg.GetComponent<AudioSourceComponent>(emitter));
    audio.GetCommandBuffer().Playback(&reg);
    Check(reg.HasComponent<AudioSinkComponent>(emitter), "Spatial emitter spawned sink");

    SpatialAudioSystem spatial;
    ContextFacade ctx(&reg, 0.016F, nullptr, nullptr);
    spatial(ctx, emitter, reg.GetComponent<GlobalTransformComponent>(emitter),
            reg.GetComponent<AudioSourceComponent>(emitter), reg.GetComponent<AudioSinkComponent>(emitter));

    MIX_Track* track = reg.Get<AudioTrackCache>().Track(emitter);
    Check(track != nullptr, "Spatial emitter has cached track");
    const float expectedSpatialTrackGain = 0.9F * (1.0F / 1.5F);
    Check(std::abs(MIX_GetTrackGain(track) - expectedSpatialTrackGain) < 1e-3F,
          "SpatialAudioSystem applied distance attenuation to track gain");

    // Mutate master + sfx bus volumes and trigger a duck on sfx.
    audio.SetBusVolume(AudioBus::Master, 0.8F);
    audio.SetBusVolume(AudioBus::Sfx, 0.5F);
    audio.DuckBus(AudioBus::Sfx, 0.5F, 0.0F, 0.5F, 0.2F);

    // CRITICAL: bus volume / ducking must NEVER clobber SpatialAudioSystem's per-track gain.
    Check(std::abs(MIX_GetTrackGain(track) - expectedSpatialTrackGain) < 1e-3F,
          "Bus volume and ducking do NOT clobber spatial track gain");
    Check(std::abs(audio.GetBusVolume(AudioBus::Sfx) - 0.5F) < 1e-5F,
          "Ducking does NOT mutate persisted user bus volume");
    const float expectedEffective = 0.8F * 0.5F * 0.5F * expectedSpatialTrackGain * 1.25F;
    Check(std::abs(audio.ComputeEffectiveGain(AudioBus::Sfx, expectedSpatialTrackGain, 1.25F) - expectedEffective) <
              1e-4F,
          "ComputeEffectiveGain multiplies master * bus * duck * track * replayGain");

    // Bus fade interpolation.
    audio.FadeBus(AudioBus::Music, 0.2F, 1.0F);
    audio.UpdateMixer(0.5F);
    Check(std::abs(audio.GetBusVolume(AudioBus::Music) - 0.6F) < 1e-4F, "FadeBus reaches midpoint at half duration");
    audio.UpdateMixer(0.6F);
    Check(std::abs(audio.GetBusVolume(AudioBus::Music) - 0.2F) < 1e-4F, "FadeBus clamps to target at completion");

    // Bus name parsing (zero-alloc ASCII case-insensitive lookup).
    Check(AudioSystem::ParseBusName("master") == AudioBus::Master, "ParseBusName parses lowercase master");
    Check(AudioSystem::ParseBusName("MUSIC") == AudioBus::Music, "ParseBusName parses uppercase MUSIC");
    Check(AudioSystem::ParseBusName("SfX") == AudioBus::Sfx, "ParseBusName parses mixed-case SfX");
    Check(AudioSystem::ParseBusName("Ambience") == AudioBus::Ambience, "ParseBusName parses Ambience");
    Check(AudioSystem::ParseBusName("uI") == AudioBus::Ui, "ParseBusName parses uI");
    Check(!AudioSystem::ParseBusName("").has_value(), "ParseBusName rejects empty string");
    Check(!AudioSystem::ParseBusName("unknown").has_value(), "ParseBusName rejects unknown bus");
    Check(!AudioSystem::ParseBusName("music ").has_value(), "ParseBusName rejects trailing whitespace");

    audio.Shutdown();
  }
  std::filesystem::remove_all(tempDir, ec);
}

void TestPauseSafeTrackPoolUnderVoicePressure() {
  const auto tempDir = std::filesystem::temp_directory_path() / "octarine_pause_pool_test";
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  std::filesystem::create_directories(tempDir, ec);
  const auto wavPath = tempDir / "loop.wav";
  WriteSyntheticSineWav(wavPath, 22050, 0.5F, 0.2);

  AudioSystem audio;
  Registry reg;
  GameConfig cfg;
  cfg.GetEngineOptions().audioEnabled = true;
  cfg.GetEngineOptions().audioTrackPoolInitial = 2;
  cfg.GetEngineOptions().audioTrackPoolMax = 2;
  reg.Set<GameConfig>(cfg);
  reg.Set<AssetManager>(AssetManager{});
  reg.Set<AudioTrackCache>(AudioTrackCache{});
  reg.Set<octarine::AudioGainRegistry>(octarine::AudioGainRegistry{});
  auto bus = std::make_unique<EventBus>();

  const bool ready = SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy") && audio.Init(&reg, bus);
  Check(ready, "Pause-safe pool AudioSystem initializes with pool cap 2");
  if (ready) {
    reg.Get<AssetManager>().AddAudioClip(audio.Mixer(), "sfx_loop", wavPath.string());

    const Entity ent = reg.CreateEntity();
    reg.AddComponent(ent, AudioSourceComponent("sfx_loop", 0.7F, 1.0F, true, true, true));
    audio(ent, reg.GetComponent<AudioSourceComponent>(ent));
    audio.GetCommandBuffer().Playback(&reg);
    Check(reg.HasComponent<AudioSinkComponent>(ent), "Paused-test entity spawned sink");

    const AudioTrackCache::Entry* beforePause = reg.Get<AudioTrackCache>().Lookup(ent);
    Check(beforePause != nullptr && beforePause->track != nullptr, "Entity owns track before pause");
    MIX_Track* ownedTrack = beforePause->track;
    const std::uint32_t ownedGen = beforePause->generation;

    // Pause sfx bus: MIX_TrackPlaying() becomes false, MIX_TrackPaused() becomes true.
    audio.PauseBus(AudioBus::Sfx);
    Check(audio.IsBusPaused(AudioBus::Sfx), "Sfx bus reports paused");
    CheckEq(audio.PausedTrackCount(), std::size_t{1}, "Paused track count is 1");

    // Tick AudioSystem while paused: must NOT mark finished or despawn.
    audio(ent, reg.GetComponent<AudioSourceComponent>(ent));
    audio.GetCommandBuffer().Playback(&reg);
    reg.Update(0.0F);
    Check(reg.IsAlive(ent), "Paused entity is NOT despawned by AudioSystem::operator()");
    Check(!reg.GetComponent<AudioSinkComponent>(ent).finished, "Paused entity sink is NOT marked finished");

    // Apply heavy voice pressure (pool cap is 2; 1 slot is paused): paused track must NEVER be stolen.
    for (int i = 0; i < 6; ++i) {
      audio.OnAudioPlay(AudioPlayEvent("sfx_loop", 0.5F, false, 1.0F, "ui"));
    }
    audio(ent, reg.GetComponent<AudioSourceComponent>(ent));
    const AudioTrackCache::Entry* afterPressure = reg.Get<AudioTrackCache>().Lookup(ent);
    Check(afterPressure != nullptr && afterPressure->track == ownedTrack && afterPressure->generation == ownedGen,
          "Paused track is NEVER stolen or recycled under voice pressure");
    Check(!reg.GetComponent<AudioSinkComponent>(ent).finished, "Paused entity remains active after voice pressure");

    // Resume and verify track resumes cleanly, then stop bus to verify clean finish + despawn.
    audio.ResumeBus(AudioBus::Sfx);
    Check(!audio.IsBusPaused(AudioBus::Sfx), "Sfx bus resumed");
    CheckEq(audio.PausedTrackCount(), std::size_t{0}, "Paused track count returns to 0 on resume");

    audio.StopBus(AudioBus::Sfx);
    audio(ent, reg.GetComponent<AudioSourceComponent>(ent));
    audio.GetCommandBuffer().Playback(&reg);
    reg.Update(0.0F);
    Check(!reg.IsAlive(ent), "Stopping bus allows despawnOnFinish entity to finish and despawn");

    audio.Shutdown();
  }
  std::filesystem::remove_all(tempDir, ec);
}

void TestPhaseLockedStemsAndDuckingEnvelopes() {
  const auto tempDir = std::filesystem::temp_directory_path() / "octarine_stems_duck_test";
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  std::filesystem::create_directories(tempDir, ec);
  const auto wavPath = tempDir / "stem.wav";
  WriteSyntheticSineWav(wavPath, 22050, 0.5F, 0.2);

  AudioSystem audio;
  Registry reg;
  GameConfig cfg;
  cfg.GetEngineOptions().audioEnabled = true;
  reg.Set<GameConfig>(cfg);
  reg.Set<AssetManager>(AssetManager{});
  reg.Set<AudioTrackCache>(AudioTrackCache{});
  auto bus = std::make_unique<EventBus>();

  const bool ready = SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy") && audio.Init(&reg, bus);
  Check(ready, "Stems/ducking AudioSystem initializes");
  if (ready) {
    reg.Get<AssetManager>().AddAudioClip(audio.Mixer(), "bgm_base", wavPath.string());
    reg.Get<AssetManager>().AddAudioClip(audio.Mixer(), "bgm_combat", wavPath.string());

    const std::vector<AudioStemSpec> stems = {
        {.name = "base", .asset = "bgm_base", .gain = 1.0F, .loop = true},
        {.name = "combat", .asset = "bgm_combat", .gain = 0.0F, .loop = true},
    };
    Check(audio.PlayStems("act1", stems), "PlayStems starts synchronized stem group");
    Check(audio.HasStemGroup("act1"), "Stem group is tracked as active");
    Check(std::abs(audio.GetStemGain("act1", "base") - 1.0F) < 1e-5F, "Base stem starts at gain 1.0");
    Check(std::abs(audio.GetStemGain("act1", "combat") - 0.0F) < 1e-5F, "Combat stem starts at gain 0.0");

    Check(audio.SetStemGain("act1", "combat", 0.8F, 1.0F), "SetStemGain starts smooth fade");
    audio.UpdateMixer(0.5F);
    Check(std::abs(audio.GetStemGain("act1", "combat") - 0.4F) < 1e-4F, "Stem fade hits midpoint 0.4 at 0.5s");
    audio.UpdateMixer(0.5F);
    Check(std::abs(audio.GetStemGain("act1", "combat") - 0.8F) < 1e-4F, "Stem fade reaches target 0.8 at 1.0s");

    // Ducking envelope: attack 0.1s -> hold 0.2s -> release 0.4s to target 0.2.
    audio.SetBusVolume(AudioBus::Music, 0.75F);
    audio.DuckBus(AudioBus::Music, 0.2F, 0.1F, 0.2F, 0.4F);
    audio.UpdateMixer(0.05F);  // mid-attack: 1.0 -> 0.2 halfway = 0.6
    Check(std::abs(audio.GetBusDuckGain(AudioBus::Music) - 0.6F) < 1e-3F, "Duck attack midpoint is 0.6");
    audio.UpdateMixer(0.10F);  // t=0.15s (inside hold [0.1, 0.3])
    Check(std::abs(audio.GetBusDuckGain(AudioBus::Music) - 0.2F) < 1e-3F, "Duck hold maintains target 0.2");
    audio.UpdateMixer(0.35F);  // t=0.50s (halfway through release [0.3, 0.7])
    Check(std::abs(audio.GetBusDuckGain(AudioBus::Music) - 0.6F) < 1e-3F, "Duck release midpoint is 0.6");
    audio.UpdateMixer(0.25F);  // t=0.75s (finished)
    Check(std::abs(audio.GetBusDuckGain(AudioBus::Music) - 1.0F) < 1e-4F, "Duck returns to 1.0 after release");
    Check(std::abs(audio.GetBusVolume(AudioBus::Music) - 0.75F) < 1e-5F, "User bus volume unchanged after duck");

    // Overlapping ducks stack multiplicatively.
    audio.DuckBus(AudioBus::Music, 0.5F, 0.0F, 0.5F, 0.0F);
    audio.DuckBus(AudioBus::Music, 0.5F, 0.0F, 0.5F, 0.0F);
    Check(std::abs(audio.GetBusDuckGain(AudioBus::Music) - 0.25F) < 1e-4F, "Overlapping ducks stack multiplicatively");

    // StopStems with fade.
    audio.StopStems("act1", 0.4F);
    audio.UpdateMixer(0.2F);
    Check(audio.HasStemGroup("act1"), "Stem group remains active mid-stop-fade");
    audio.UpdateMixer(0.25F);
    Check(!audio.HasStemGroup("act1"), "Stem group removed after stop fade completes");

    audio.Shutdown();
  }
  std::filesystem::remove_all(tempDir, ec);
}

void TestHotplugDeviceRecovery() {
  AudioSystem audio;
  Registry reg;
  GameConfig cfg;
  cfg.GetEngineOptions().audioEnabled = true;
  reg.Set<GameConfig>(cfg);
  reg.Set<EngineContext>(EngineContext{});
  reg.Set<AudioTrackCache>(AudioTrackCache{});
  auto bus = std::make_unique<EventBus>();

  const bool ready = SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy") && audio.Init(&reg, bus);
  Check(ready, "Hotplug AudioSystem initializes");
  if (ready) {
    reg.Get<EngineContext>().mixer = audio.Mixer();
    audio.SetBusVolume(AudioBus::Music, 0.42F);

    // Recording device events must be ignored.
    SDL_AudioDeviceEvent recEv{};
    recEv.type = SDL_EVENT_AUDIO_DEVICE_REMOVED;
    recEv.which = 0;
    recEv.recording = true;
    Check(!audio.HandleAudioDeviceEvent(recEv), "Recording device removal returns false");
    Check(!audio.IsDeviceLost(), "Recording device removal does not mark playback lost");

    // Simulate total playback device removal followed by reconnect.
    SDL_AudioDeviceEvent rmEv{};
    rmEv.type = SDL_EVENT_AUDIO_DEVICE_REMOVED;
    rmEv.which = 0;
    rmEv.recording = false;
    Check(!audio.HandleAudioDeviceEvent(rmEv), "Playback removal waits for reconnect");
    Check(audio.IsDeviceLost(), "Playback removal marks device lost");

    SDL_AudioDeviceEvent addEv{};
    addEv.type = SDL_EVENT_AUDIO_DEVICE_ADDED;
    addEv.which = 1;
    addEv.recording = false;
    Check(audio.HandleAudioDeviceEvent(addEv), "Playback reconnect recovers mixer");
    Check(!audio.IsDeviceLost(), "Device lost flag clears after recovery");
    CheckEq(audio.DeviceRecoveryCount(), 1, "Device recovery count increments");
    Check(audio.Mixer() != nullptr, "Recovered mixer pointer is valid");
    Check(reg.Get<EngineContext>().mixer == audio.Mixer(), "EngineContext mixer updated on recovery");
    Check(audio.TrackPoolSize() > 0U, "Track pool rebuilt after hotplug recovery");
    Check(std::abs(audio.GetBusVolume(AudioBus::Music) - 0.42F) < 1e-5F, "Bus volumes preserved across recovery");

    audio.Shutdown();
  }
}

void TestNonDestructiveOggWavReplayGainAndManifest() {
  const auto tempDir = std::filesystem::temp_directory_path() / "octarine_replaygain_test";
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  std::filesystem::create_directories(tempDir, ec);

  const auto wavPath = tempDir / "quiet.wav";
  const auto oggPath = tempDir / "quiet.ogg";
  WriteSyntheticSineWav(wavPath, 48000, 1.0F, 0.1);

  const std::vector<std::uint8_t> originalOggBytes = DecodeBase64(kSyntheticOggSineB64);
  {
    std::ofstream out(oggPath, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(originalOggBytes.data()),
              static_cast<std::streamsize>(originalOggBytes.size()));
  }

  // 1. Measure & compute non-destructive ReplayGain for .wav.
  const auto wavRg = AudioNormalizer::ComputeReplayGain(wavPath.string(), -16.0);
  Check(wavRg.valid, "BS.1770 ReplayGain succeeds on .wav");
  Check(wavRg.measuredLufs < -20.0, "Quiet .wav measures below -20 LUFS");
  Check(wavRg.linearGain > 1.5F, "Quiet .wav yields >1.5x linear ReplayGain boost");
  const double wavTargetCheck = wavRg.measuredLufs + 20.0 * std::log10(static_cast<double>(wavRg.linearGain));
  Check(std::abs(wavTargetCheck - (-16.0)) < 0.1, "WAV ReplayGain lands within 0.1 LU of -16 LUFS");

  // 2. Measure & compute non-destructive ReplayGain for .ogg without modifying source bytes.
  const auto oggRg = AudioNormalizer::ComputeReplayGain(oggPath.string(), -16.0);
  Check(oggRg.valid, "BS.1770 ReplayGain succeeds on .ogg via MIX_CreateAudioDecoder");
  Check(oggRg.measuredLufs < -17.0, "Quiet .ogg measures below -17 LUFS");
  Check(oggRg.linearGain > 1.1F, "Quiet .ogg yields >1.1x linear ReplayGain boost");
  const double oggTargetCheck = oggRg.measuredLufs + 20.0 * std::log10(static_cast<double>(oggRg.linearGain));
  Check(std::abs(oggTargetCheck - (-16.0)) < 0.1, "OGG ReplayGain lands within 0.1 LU of -16 LUFS");

  // Verify .ogg bytes on disk are bit-for-bit identical.
  std::ifstream checkIn(oggPath, std::ios::binary);
  const std::vector<std::uint8_t> afterOggBytes((std::istreambuf_iterator<char>(checkIn)),
                                                std::istreambuf_iterator<char>());
  Check(afterOggBytes == originalOggBytes, "Source .ogg bytes remain 100% unmodified after ReplayGain analysis");

  // 3. AssetCatalog manifest round-trip preserves replay_gain, and AudioSystem applies it on playback.
  sol::state lua;
  AssetCatalog catalog;
  CatalogEntry oggEntry{};
  oggEntry.type = AssetType::Audio;
  oggEntry.id = "bgm_quiet";
  oggEntry.fullPath = oggPath.string();
  oggEntry.normalize = true;
  catalog.InsertOrReplace(oggEntry);
  catalog.SetAudioReplayGain("bgm_quiet", oggRg.linearGain);

  const auto manifestPath = tempDir / "asset_manifest.lua";
  Check(catalog.WriteManifest(manifestPath.string(), tempDir.string()), "AssetCatalog writes replay_gain manifest");

  AssetCatalog reloaded;
  Check(reloaded.LoadManifest(manifestPath.string(), lua, tempDir.string()), "AssetCatalog reloads manifest");
  const CatalogEntry* loadedEntry = reloaded.Find("bgm_quiet");
  Check(loadedEntry != nullptr, "Reloaded manifest contains bgm_quiet");
  Check(loadedEntry != nullptr && std::abs(loadedEntry->replayGain - oggRg.linearGain) < 1e-4F,
        "Manifest round-trip preserves replay_gain linear multiplier");

  // Verify AudioSystem applies manifest ReplayGain on playback.
  AudioSystem audio;
  Registry reg;
  GameConfig cfg;
  cfg.GetEngineOptions().audioEnabled = true;
  reg.Set<GameConfig>(cfg);
  reg.Set<AssetManager>(AssetManager{});
  reg.Set<AudioTrackCache>(AudioTrackCache{});
  auto bus = std::make_unique<EventBus>();
  const bool ready = SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy") && audio.Init(&reg, bus);
  Check(ready, "ReplayGain playback AudioSystem initializes");
  if (ready) {
    auto& assets = reg.Get<AssetManager>();
    assets.GetCatalog().InsertOrReplace(*loadedEntry);
    assets.AddAudioClip(audio.Mixer(), "bgm_quiet", oggPath.string());
    Check(std::abs(audio.ResolveClipReplayGain("bgm_quiet") - oggRg.linearGain) < 1e-4F,
          "AudioSystem resolves manifest replayGain");

    const Entity ent = reg.CreateEntity();
    reg.AddComponent(ent, AudioSourceComponent("bgm_quiet", 0.5F, 1.0F, true, true, false));
    audio(ent, reg.GetComponent<AudioSourceComponent>(ent));
    audio.GetCommandBuffer().Playback(&reg);
    MIX_Track* track = reg.Get<AudioTrackCache>().Track(ent);
    Check(track != nullptr, "ReplayGain entity acquired track");
    if (track != nullptr) {
      Check(std::abs(MIX_GetTrackGain(track) - (0.5F * oggRg.linearGain)) < 1e-3F,
            "AudioSystem applies trackGain * replayGain on playback");
      // SpatialAudioSystem must preserve sink.replayGain on both non-spatial and spatial updates.
      reg.AddComponent(ent, GlobalTransformComponent{{0.0F, 0.0F}, {1.0F, 1.0F}, 0.0F});
      reg.Set<AudioListenerCache>(AudioListenerCache{});
      SpatialAudioSystem spatialSys;
      ContextFacade spatialCtx(&reg, 0.016F, nullptr, nullptr);
      spatialSys(spatialCtx, ent, reg.GetComponent<GlobalTransformComponent>(ent),
                 reg.GetComponent<AudioSourceComponent>(ent), reg.GetComponent<AudioSinkComponent>(ent));
      Check(std::abs(MIX_GetTrackGain(track) - (0.5F * oggRg.linearGain)) < 1e-3F,
            "SpatialAudioSystem preserves ReplayGain on non-spatial source");
    }
    // Verify OnSceneUnload stops active tracks and clears stem/pause state cleanly.
    audio.OnSceneUnload();
    audio(ent, reg.GetComponent<AudioSourceComponent>(ent));
    Check(reg.GetComponent<AudioSinkComponent>(ent).finished,
          "OnSceneUnload stops active tracks so sinks finish cleanly");
    audio.Shutdown();
  }

  std::filesystem::remove_all(tempDir, ec);
}

void TestAudioLuaModuleBindings() {
  const auto tempDir = std::filesystem::temp_directory_path() / "octarine_audio_lua_test";
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  std::filesystem::create_directories(tempDir, ec);
  const auto wavPath = tempDir / "lua_stem.wav";
  WriteSyntheticSineWav(wavPath, 22050, 0.5F, 0.2);

  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table, sol::lib::math);

  Registry reg;
  GameConfig cfg;
  cfg.GetEngineOptions().audioEnabled = true;
  reg.Set<GameConfig>(cfg);
  reg.Set<AssetManager>(AssetManager{});
  reg.Set<AudioTrackCache>(AudioTrackCache{});
  auto bus = std::make_unique<EventBus>();
  EngineContext ectx{};
  ectx.eventBus = bus.get();
  reg.Set<EngineContext>(ectx);

  AudioSystem audio;
  const bool ready = SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy") && audio.Init(&reg, bus);
  Check(ready, "Lua audio bindings test initializes AudioSystem");
  if (ready) {
    reg.Get<AssetManager>().AddAudioClip(audio.Mixer(), "stem_a", wavPath.string());
    reg.Get<AssetManager>().AddAudioClip(audio.Mixer(), "stem_b", wavPath.string());

    struct StubLuaBindingContext final : LuaBindingContext {
      Registry* reg = nullptr;
      EngineContext* ctx = nullptr;
      [[nodiscard]] Registry* GetRegistry() const override { return reg; }
      [[nodiscard]] SDL_Renderer* GetRenderer() const override { return nullptr; }
      [[nodiscard]] EngineContext& GetContext() override { return *ctx; }
      void LoadScene(const std::string&) override {}
      void ReloadScene() override {}
      void StopScene() override {}
      void TrackSceneAssets(const std::vector<std::string>&) override {}
      [[nodiscard]] bool IsBakeMode() const override { return false; }
      void RecordBakeValidationFailures(int) override {}
      [[nodiscard]] std::string GetProjectPath() const override { return {}; }
      std::string GetSaveDataPath() override { return {}; }
      void RequestQuit() override {}
    };
    StubLuaBindingContext bindCtx;
    bindCtx.reg = &reg;
    bindCtx.ctx = &reg.Get<EngineContext>();
    LuaModuleBinding<AudioModule>::install(lua, bindCtx);

    const auto res = lua.safe_script(R"(
      audio.set_bus_volume("music", 0.65)
      got_music = audio.get_bus_volume("music")
      audio.fade_bus("ambience", 0.3, 1.0)
      audio.pause_bus("ui")
      audio.resume_bus("ui")
      audio.duck_bus("music", 0.4, 0.0, 0.5, 0.2)
      stems_ok = audio.play_stems("battle", {
        { name = "base", asset = "stem_a", gain = 1.0, loop = true },
        { name = "intense", asset = "stem_b", gain = 0.0, loop = true },
      }, { bus = "music" })
      stem_gain_ok = audio.set_stem_gain("battle", "intense", 0.9, 0.0)
      audio.play("stem_a", 0.5, 1.0, "ui")
      play_sound("stem_a", 0.5, 1.0, "sfx")
      audio.set_master_volume(0.5)
      audio.set_sfx_volume(0.6, false)
      got_master_bus = audio.get_bus_volume("master")
      got_sfx_bus = audio.get_bus_volume("sfx")
      audio.stop_stems("battle", 0.0)
      audio.stop_bus("ui")
    )");
    Check(res.valid(), "Lua audio.* multi-bus/stem/duck script executes cleanly");
    if (res.valid()) {
      Check(std::abs(lua["got_music"].get<float>() - 0.65F) < 1e-5F, "Lua audio.get_bus_volume returns set value");
      Check(std::abs(reg.Get<GameConfig>().GetEngineOptions().masterVolume - 0.5F) < 1e-5F,
            "Lua audio.set_master_volume updates GameConfig masterVolume");
      Check(std::abs(lua["got_master_bus"].get<float>() - 1.0F) < 1e-5F,
            "Lua audio.set_master_volume does not double-attenuate master bus");
      Check(std::abs(lua["got_sfx_bus"].get<float>() - 0.6F) < 1e-5F, "Lua audio.set_sfx_volume sets sfx bus volume");
      Check(std::abs(reg.Get<octarine::AudioGainRegistry>().sfx_volume - 1.0F) < 1e-5F,
            "Lua audio.set_sfx_volume keeps AudioGainRegistry::sfx_volume at 1.0 to avoid squaring");
      Check(lua["stems_ok"].get<bool>(), "Lua audio.play_stems succeeds");
      Check(lua["stem_gain_ok"].get<bool>(), "Lua audio.set_stem_gain succeeds");
      Check(!audio.HasStemGroup("battle"), "Lua audio.stop_stems cleans up stem group");
    }
    audio.Shutdown();
  }
  std::filesystem::remove_all(tempDir, ec);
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
  TestMultiBusMixerAndSpatialPreservation();
  TestPauseSafeTrackPoolUnderVoicePressure();
  TestPhaseLockedStemsAndDuckingEnvelopes();
  TestHotplugDeviceRecovery();
  TestNonDestructiveOggWavReplayGainAndManifest();
  TestAudioLuaModuleBindings();
  return octarine::test::ReportSummary("OctarineAudioSystemsTest");
}
