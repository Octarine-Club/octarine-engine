#include <SDL3/SDL.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <sol/sol.hpp>
#include <string>
#include <vector>

#include "Components/GlobalTransformComponent.h"
#include "Components/PositionComponent.h"
#include "Components/RigidBodyComponent.h"
#include "Components/ViewportInfo.h"
#include "ECS/Registry.h"
#include "ECS/StateInspector.h"
#include "EventBus/EventBus.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "General/SimRandom.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/Modules/CameraAndReplayLuaBinding.h"
#include "Systems/InputRecorder.h"
#include "Systems/InputSystem.h"
#include "Systems/TransformSystem.h"
#include "Systems/VelocityIntegrationSystem.h"
#include "TestHarness.h"

namespace {

using octarine::test::Check;
using octarine::test::CheckEq;

struct DeterministicSimHarness {
  Registry registry;
  std::unique_ptr<EventBus> eventBus = std::make_unique<EventBus>();
  Entity actor{kInvalidEntityID};
  float fixedDt = 1.0f / 60.0f;

  void Init(const std::uint32_t seed) {
    sim_random::Seed(seed);

    GameConfig cfg{};
    cfg.windowWidth = 1280;
    cfg.windowHeight = 720;
    cfg.playableAreaWidth = 2000.0f;
    cfg.playableAreaHeight = 2000.0f;
    cfg.GetEngineOptions().fixedStepDt = fixedDt;
    registry.Set<GameConfig>(cfg);

    ViewportInfo vp{};
    vp.x = 0.0f;
    vp.y = 0.0f;
    vp.width = 1280.0f;
    vp.height = 720.0f;
    vp.isFocused = true;
    vp.isHovered = true;
    registry.Set<ViewportInfo>(vp);

    auto& input = registry.Set<InputSystem>(InputSystem{});
    input.SubscribeToEvents(eventBus, &registry);

    auto vel = registry.RegisterParallelSystem<PositionComponent, RigidBodyComponent>(VelocityIntegrationSystem{});
    auto trans = registry.RegisterBulkSystem<GlobalTransformComponent>(TransformSystem{});
    registry.Order(trans).After(vel);

    actor = registry.CreateEntity();
    registry.AddComponent(actor, PositionComponent{glm::vec2(100.0f, 100.0f)});
    registry.AddComponent(actor, RigidBodyComponent{glm::vec2(0.0f, 0.0f)});
    registry.AddComponent(actor, GlobalTransformComponent{});
  }

  void StepOneTick() {
    auto& input = registry.Get<InputSystem>();
    auto& body = registry.GetComponent<RigidBodyComponent>(actor);

    float vx = 0.0f;
    float vy = 0.0f;
    if (input.IsKeyDown("d")) vx += 180.0f;
    if (input.IsKeyDown("a")) vx -= 180.0f;
    if (input.IsKeyDown("s")) vy += 180.0f;
    if (input.IsKeyDown("w")) vy -= 180.0f;
    if (input.IsMouseDown(1)) {
      vx += 45.0f;
    }
    const float stickX = input.GamepadAxis("leftx", 0.1f);
    vx += stickX * 120.0f;
    if (input.IsKeyPressed("space")) {
      // Deterministic SimRandom jump impulse
      vy -= 60.0f + sim_random::RangeFloat(0.0f, 20.0f);
    }

    body.velocity = glm::vec2(vx, vy);
    input.SetSimEdgePhase(true);
    registry.UpdateSimulation(fixedDt);
    input.ClearPerFrameInput();
    input.SetSimEdgePhase(false);
  }
};

void TestSerializationValidationAndRoundTrip() {
  InputRecorder rec;
  InputRecorder::ReplayMetadata meta{};
  meta.seed = 424242u;
  meta.fixedStepDt = 1.0f / 60.0f;
  meta.initialScene = "scripts/scenes/expedition.lua";

  const std::filesystem::path tmpFile = std::filesystem::temp_directory_path() / "octarine_test_serialize.ocrp";
  Check(rec.StartRecording(tmpFile.string(), meta), "StartRecording succeeds with valid path");
  rec.RecordKey(SDL_SCANCODE_D, SDLK_D, SDL_KMOD_NONE, true);
  rec.AdvanceTick();
  rec.RecordMouseMotion(320.0f, 240.0f);
  rec.RecordMouseButton(1, 320.0f, 240.0f, true);
  rec.RecordMouseWheel(0.0f, 1.5f);
  rec.AdvanceTick();
  rec.RecordGamepadButton(1, SDL_GAMEPAD_BUTTON_SOUTH, true);
  rec.RecordGamepadAxis(SDL_GAMEPAD_AXIS_LEFTX, 0.75f);
  rec.AdvanceTick();
  rec.RecordKey(SDL_SCANCODE_D, SDLK_D, SDL_KMOD_NONE, false);

  const std::vector<std::uint8_t> bytes = rec.Serialize();
  Check(bytes.size() > 24, "Serialized OCRP stream is non-empty");
  Check(bytes[0] == 'O' && bytes[1] == 'C' && bytes[2] == 'R' && bytes[3] == 'P', "Serialized stream starts with OCRP");

  InputRecorder loaded;
  Check(loaded.Deserialize(bytes), "Deserialize succeeds on valid OCRP stream");
  CheckEq(loaded.GetMetadata().seed, 424242u, "Deserialized seed matches");
  CheckEq(loaded.GetMetadata().initialScene, meta.initialScene, "Deserialized initialScene matches");
  CheckEq(loaded.GetEventCount(), rec.GetEventCount(), "Deserialized event count matches");

  // Corrupt magic rejection
  std::vector<std::uint8_t> badMagic = bytes;
  badMagic[0] = 'X';
  Check(!loaded.Deserialize(badMagic), "Deserialize rejects invalid magic");

  // Truncated buffer rejection
  std::vector<std::uint8_t> truncated(bytes.begin(), bytes.begin() + 12);
  Check(!loaded.Deserialize(truncated), "Deserialize rejects truncated stream");
}

void TestRecordSaveLoadPlaybackBitIdenticalHash() {
  constexpr std::uint32_t kSeed = 1337001u;
  constexpr int kTotalTicks = 60;
  const std::filesystem::path replayPath = std::filesystem::temp_directory_path() / "octarine_roundtrip_test.ocrp";

  // 1. Live recording run
  DeterministicSimHarness recordRun;
  recordRun.Init(kSeed);

  InputRecorder recorder;
  InputRecorder::ReplayMetadata meta{kSeed, recordRun.fixedDt, "test_arena"};
  Check(recorder.StartRecording(replayPath.string(), meta), "StartRecording succeeds");

  auto emitAndRecordKey = [&](const SDL_Scancode sc, const SDL_Keycode kc, const bool down) {
    recorder.RecordKey(sc, kc, SDL_KMOD_NONE, down);
    recordRun.eventBus->EmitEvent<KeyInputEvent>(KeyInputEvent(kc, SDL_KMOD_NONE, down));
  };

  for (int tick = 0; tick < kTotalTicks; ++tick) {
    if (tick == 2) emitAndRecordKey(SDL_SCANCODE_D, SDLK_D, true);
    if (tick == 10) emitAndRecordKey(SDL_SCANCODE_SPACE, SDLK_SPACE, true);
    if (tick == 11) emitAndRecordKey(SDL_SCANCODE_SPACE, SDLK_SPACE, false);
    if (tick == 15) {
      recorder.RecordMouseButton(1, 500.0f, 300.0f, true);
      SDL_MouseButtonEvent mb{};
      mb.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
      mb.button = 1;
      mb.down = true;
      mb.x = 500.0f;
      mb.y = 300.0f;
      recordRun.eventBus->EmitEvent<MouseInputEvent>(mb);
    }
    if (tick == 25) {
      recorder.RecordGamepadAxis(SDL_GAMEPAD_AXIS_LEFTX, -0.5f);
      recordRun.registry.Get<InputSystem>().SetGamepadAxis(SDL_GAMEPAD_AXIS_LEFTX, -0.5f);
    }
    if (tick == 35) emitAndRecordKey(SDL_SCANCODE_D, SDLK_D, false);
    if (tick == 40) {
      recorder.RecordMouseButton(1, 500.0f, 300.0f, false);
      SDL_MouseButtonEvent mb{};
      mb.type = SDL_EVENT_MOUSE_BUTTON_UP;
      mb.button = 1;
      mb.down = false;
      mb.x = 500.0f;
      mb.y = 300.0f;
      recordRun.eventBus->EmitEvent<MouseInputEvent>(mb);
    }
    if (tick == 45) emitAndRecordKey(SDL_SCANCODE_S, SDLK_S, true);

    recordRun.StepOneTick();
    recorder.AdvanceTick();
  }

  Check(recorder.StopRecording(), "StopRecording saves binary replay file");
  recordRun.registry.ValidateInvariants();
  const std::uint64_t recordedHash = octarine::inspect::StateInspector::ComputeStateHash(recordRun.registry);

  // 2. Headless playback run from saved file
  DeterministicSimHarness playbackRun;
  InputRecorder player;
  Check(player.StartPlayback(replayPath.string()), "StartPlayback loads saved OCRP file");
  Check(player.ShouldSuppressLiveInput(), "Playback suppresses live gameplay inputs");
  playbackRun.Init(player.GetMetadata().seed);

  for (int tick = 0; tick < kTotalTicks; ++tick) {
    static_cast<void>(player.ApplyTickInputs(*playbackRun.eventBus, &playbackRun.registry.Get<InputSystem>()));
    playbackRun.StepOneTick();
    player.AdvanceTick();
  }

  playbackRun.registry.ValidateInvariants();
  const std::uint64_t playbackHash = octarine::inspect::StateInspector::ComputeStateHash(playbackRun.registry);
  CheckEq(playbackHash, recordedHash,
          "Headless replay playback produces bit-identical StateInspector::ComputeStateHash");

  // 3. Crafted truncated replay claiming 10M events must be rejected without huge reserve (A3).
  std::vector<std::uint8_t> crafted = {'O',  'C',  'R',  'P', 1, 0, 0, 0,  // version 1
                                       0,    0,    0,    0,                // seed
                                       0,    0,    0,    0,                // fixedStepDt
                                       0,    0,    0,    0,   0, 0, 0, 0,  // totalTicks
                                       0,    0,                            // sceneLen = 0
                                       0x80, 0x96, 0x98, 0x00};            // eventCount = 10,000,000
  InputRecorder craftedLoader;
  Check(!craftedLoader.Deserialize(crafted), "Deserialize rejects truncated header claiming huge event count");

  std::error_code ec;
  std::filesystem::remove(replayPath, ec);
}

class MinimalReplayLuaContext final : public LuaBindingContext {
 public:
  explicit MinimalReplayLuaContext(Registry* reg, std::string saveDir) : registry_(reg), saveDir_(std::move(saveDir)) {}
  [[nodiscard]] Registry* GetRegistry() const override { return registry_; }
  [[nodiscard]] SDL_Renderer* GetRenderer() const override { return nullptr; }
  EngineContext& GetContext() override { return engineCtx_; }
  void LoadScene(const std::string&) override {}
  void ReloadScene() override {}
  void StopScene() override {}
  void TrackSceneAssets(const std::vector<std::string>&) override {}
  [[nodiscard]] bool IsBakeMode() const override { return false; }
  void RecordBakeValidationFailures(int) override {}
  [[nodiscard]] std::string GetProjectPath() const override { return {}; }
  std::string GetSaveDataPath() override { return saveDir_; }
  void RequestQuit() override {}

 private:
  Registry* registry_ = nullptr;
  std::string saveDir_{};
  EngineContext engineCtx_{};
};

void TestLuaReplayBindings() {
  Registry registry;
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table);
  const std::filesystem::path saveDir = std::filesystem::temp_directory_path() / "octarine_lua_replay_save_test";
  std::error_code ec;
  std::filesystem::remove_all(saveDir, ec);
  std::filesystem::create_directories(saveDir, ec);

  MinimalReplayLuaContext ctx(&registry, saveDir.string());
  LuaModuleBinding<CameraAndReplayModule>::install(lua, ctx);

  lua.script(R"(
    assert(not replay.is_recording())
    assert(not replay.is_playing_back())
    assert(not replay.start_recording("../outside.ocrp"))
    assert(not replay.start_recording("/tmp/outside.ocrp"))
    assert(replay.start_recording("octarine_lua_replay.ocrp", { seed = 99, fixed_step_dt = 1/60, initial_scene = "menu" }))
    assert(replay.is_recording())
    assert(replay.get_tick() == 0)
    assert(replay.stop_recording())
    assert(not replay.is_recording())
    assert(replay.start_playback("octarine_lua_replay.ocrp"))
    assert(replay.is_playing_back())
    replay.stop_playback()
    assert(not replay.is_playing_back())
  )");

  registry.ValidateInvariants();
  CheckEq(registry.Get<InputRecorder>().GetMetadata().seed, 99u, "Lua replay.start_recording stores metadata seed");
  std::filesystem::remove_all(saveDir, ec);
}

}  // namespace

OCTARINE_TEST_SUITE(InputRecorderTest) {
  TestSerializationValidationAndRoundTrip();
  TestRecordSaveLoadPlaybackBitIdenticalHash();
  TestLuaReplayBindings();
  return octarine::test::ReportSummary("InputRecorderTest");
}
