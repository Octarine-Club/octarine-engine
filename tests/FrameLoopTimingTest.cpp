#include <SDL3/SDL.h>

#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <sol/sol.hpp>
#include <string>
#include <unordered_map>

#include "Components/GlobalTransformComponent.h"
#include "Components/PositionComponent.h"
#include "Components/RigidBodyComponent.h"
#include "Components/ScriptComponent.h"
#include "Components/ViewportInfo.h"
#include "ECS/Registry.h"
#include "Engine/FrameLoop.h"
#include "EventBus/EventBus.h"
#include "Events/KeyInputEvent.h"
#include "Game/EngineOptions.h"
#include "Game/GameConfig.h"
#include "Renderer/RenderQueue.h"
#include "Systems/InputSystem.h"
#include "Systems/ScriptSystem.h"
#include "Systems/TransformSystem.h"
#include "Systems/VelocityIntegrationSystem.h"
#include "TestHarness.h"

using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

bool NearlyEqual(const float a, const float b, const float eps = 1e-4F) { return std::abs(a - b) <= eps; }

struct TimingFixture {
  Registry registry;
  std::unique_ptr<EventBus> eventBus = std::make_unique<EventBus>();
  sol::state lua;
  std::unique_ptr<FrameLoop> frameLoop;

  TimingFixture() {
    lua.open_libraries(sol::lib::base, sol::lib::table);
    GameConfig config;
    config.windowWidth = 1280;
    config.windowHeight = 720;
    config.GetEngineOptions().headless = false;
    registry.Set<GameConfig>(config);
    registry.Set<RenderQueue>(RenderQueue(256));

    ViewportInfo viewport;
    viewport.width = 1280.0F;
    viewport.height = 720.0F;
    viewport.isFocused = true;
    viewport.isHovered = true;
    registry.Set<ViewportInfo>(viewport);

    auto& input = registry.Set<InputSystem>(InputSystem());
    input.SubscribeToEvents(eventBus, &registry);

    frameLoop = std::make_unique<FrameLoop>(nullptr, &registry, eventBus.get(), nullptr, nullptr, lua);
  }
};

void TestDtSpikeClampAndMaxSimSteps() {
  std::cout << "[FrameLoopTiming: dt spike clamp, maxSimStepsPerFrame, config & VSync rules]\n";
  TimingFixture fx;
  auto& opts = fx.registry.Get<GameConfig>().GetEngineOptions();
  opts.fixedStepDt = 1.0F / 60.0F;
  opts.maxFrameDt = 0.10F;
  opts.maxSimStepsPerFrame = 4;

  int simRuns = 0;
  float lastSimDt = 0.0F;
  int presRuns = 0;
  float lastPresDt = 0.0F;

  fx.registry.RegisterBulkSystem([&](const ContextFacade& ctx) {
    ++simRuns;
    lastSimDt = ctx.GetDeltaTime();
  });
  auto pres = fx.registry.RegisterBulkSystem([&](const ContextFacade& ctx) {
    ++presRuns;
    lastPresDt = ctx.GetDeltaTime();
  });
  fx.registry.SetPhase(pres, SystemPhase::Presentation);

  // 5.0s hitch must clamp to 0.10s and execute at most maxSimStepsPerFrame (4) steps.
  const int steps = fx.frameLoop->Update(5.0F);
  CheckEq(steps, 4, "5.0s dt spike executes capped 4 fixed sim steps");
  CheckEq(simRuns, 4, "Simulation system ran 4 times on 5.0s spike");
  CheckEq(presRuns, 1, "Presentation system ran exactly once on 5.0s spike");
  Check(NearlyEqual(lastSimDt, 1.0F / 60.0F), "Simulation received exact fixedStepDt");
  Check(NearlyEqual(lastPresDt, 0.10F), "Presentation received clamped maxFrameDt (0.10s)");
  Check(NearlyEqual(fx.frameLoop->LastFrameDt(), 0.10F), "FrameLoop::LastFrameDt reports clamped 0.10s");
  Check(fx.frameLoop->Accumulator() < opts.fixedStepDt, "Spiral-of-death remainder discarded after cap");

  const auto* timing = fx.registry.TryGet<FrameTimingState>();
  Check(timing != nullptr && NearlyEqual(timing->frameDt, 0.10F) && NearlyEqual(timing->simDt, 1.0F / 60.0F),
        "FrameTimingState singleton synced for Lua getters");

  // Verify GameConfig parses MaxFrameDt, FixedStepDt, MaxSimStepsPerFrame.
  GameConfig parsedCfg;
  const std::unordered_map<std::string, std::string> ini = {
      {"Title", "TimingTest"},      {"StartupScript", "main.lua"}, {"MaxFrameDt", "0.05"},
      {"FixedStepDt", "0.0166667"}, {"MaxSimStepsPerFrame", "3"},
  };
  Check(parsedCfg.LoadConfig(ini), "GameConfig::LoadConfig parses timing keys");
  Check(NearlyEqual(parsedCfg.GetEngineOptions().maxFrameDt, 0.05F), "MaxFrameDt parsed from config.ini");
  Check(NearlyEqual(parsedCfg.GetEngineOptions().fixedStepDt, 0.0166667F), "FixedStepDt parsed from config.ini");
  CheckEq(parsedCfg.GetEngineOptions().maxSimStepsPerFrame, 3, "MaxSimStepsPerFrame parsed from config.ini");

  // Verify VSync software cap rule.
  EngineOptions capOpts;
  capOpts.vsync = true;
  capOpts.fpsTarget = 0;
  Check(!FrameLoop::ShouldSoftwareCapFps(capOpts, 144.0F), "VSync + fpsTarget=0 skips software spin-wait");
  capOpts.fpsTarget = 144;
  Check(!FrameLoop::ShouldSoftwareCapFps(capOpts, 144.0F), "VSync + fpsTarget==refresh skips software spin-wait");
  capOpts.fpsTarget = 60;
  Check(FrameLoop::ShouldSoftwareCapFps(capOpts, 144.0F), "VSync + lower explicit fpsTarget caps in software");
  capOpts.vsync = false;
  capOpts.fpsTarget = 120;
  Check(FrameLoop::ShouldSoftwareCapFps(capOpts, 144.0F), "VSync off + fpsTarget>0 caps in software");
}

void TestHighRefreshZeroStepAndEdgeInputPreservation() {
  std::cout << "[FrameLoopTiming: 144Hz 0-step RenderQueue & latched KeyInputEvent]\n";
  TimingFixture fx;
  auto& opts = fx.registry.Get<GameConfig>().GetEngineOptions();
  opts.fixedStepDt = 1.0F / 60.0F;
  opts.maxSimStepsPerFrame = 4;

  int simPressCount = 0;
  int presPressCount = 0;
  int presFrameCount = 0;

  fx.registry.RegisterBulkSystem([&](const ContextFacade& ctx) {
    if (ctx.GetRegistry()->Get<InputSystem>().IsKeyPressed("space")) {
      ++simPressCount;
    }
  });
  auto pres = fx.registry.RegisterBulkSystem([&](const ContextFacade& ctx) {
    ++presFrameCount;
    if (ctx.GetRegistry()->Get<InputSystem>().IsKeyPressed("space")) {
      ++presPressCount;
    }
    ctx.GetRegistry()->Get<RenderQueue>().EmplaceSquare(0, 0.0F);
  });
  fx.registry.SetPhase(pres, SystemPhase::Presentation);

  const float dt144 = 1.0F / 144.0F;  // ~6.944ms

  // Frame 1 (0-step): key down arrives.
  fx.eventBus->EmitEvent<KeyInputEvent>(SDLK_SPACE, static_cast<SDL_Keymod>(SDL_KMOD_NONE), true);
  const int steps1 = fx.frameLoop->Update(dt144);
  CheckEq(steps1, 0, "Frame 1 at 144Hz runs 0 sim steps");
  CheckEq(presFrameCount, 1, "Frame 1 runs Presentation once");
  Check(!fx.registry.Get<RenderQueue>().IsEmpty(), "Frame 1 RenderQueue is non-empty on 0-step frame");
  CheckEq(presPressCount, 1, "Presentation observed space press immediately on Frame 1");
  CheckEq(simPressCount, 0, "Simulation has not run yet on Frame 1");

  // Frame 2 (0-step): key released before Simulation runs; latched sim press must survive!
  fx.eventBus->EmitEvent<KeyInputEvent>(SDLK_SPACE, static_cast<SDL_Keymod>(SDL_KMOD_NONE), false);
  const int steps2 = fx.frameLoop->Update(dt144);
  CheckEq(steps2, 0, "Frame 2 at 144Hz runs 0 sim steps (13.89ms < 16.67ms)");
  CheckEq(presFrameCount, 2, "Frame 2 runs Presentation once");
  Check(!fx.registry.Get<RenderQueue>().IsEmpty(), "Frame 2 RenderQueue is non-empty on 0-step frame");
  CheckEq(presPressCount, 1, "Presentation did not double-see space press on Frame 2");
  CheckEq(simPressCount, 0, "Simulation still waiting for first 16.67ms tick");

  // Frame 3 (1-step): accumulator crosses 16.67ms -> Simulation observes the latched press!
  const int steps3 = fx.frameLoop->Update(dt144);
  CheckEq(steps3, 1, "Frame 3 at 144Hz runs 1 sim step (20.83ms >= 16.67ms)");
  CheckEq(presFrameCount, 3, "Frame 3 runs Presentation once");
  Check(!fx.registry.Get<RenderQueue>().IsEmpty(), "Frame 3 RenderQueue is non-empty");
  CheckEq(simPressCount, 1, "Simulation observed single-frame KeyInputEvent across 0-step frames");

  // Frame 4 (1-step): press edge is cleared and must not re-fire.
  const int steps4 = fx.frameLoop->Update(1.0F / 60.0F);
  CheckEq(steps4, 1, "Frame 4 runs 1 sim step");
  CheckEq(simPressCount, 1, "Latched KeyInputEvent cleared after step 0 (no re-fire on Frame 4)");
}

void TestMultiStepCatchUpSingleEdgeFire() {
  std::cout << "[FrameLoopTiming: multi-step catch-up fires edge input on step 0 only]\n";
  TimingFixture fx;
  auto& opts = fx.registry.Get<GameConfig>().GetEngineOptions();
  opts.fixedStepDt = 1.0F / 60.0F;
  opts.maxSimStepsPerFrame = 4;

  int simStepsRun = 0;
  int simPressObserved = 0;
  int pressStepIndex = -1;

  fx.registry.RegisterBulkSystem([&](const ContextFacade& ctx) {
    if (ctx.GetRegistry()->Get<InputSystem>().IsKeyPressed("space")) {
      ++simPressObserved;
      pressStepIndex = simStepsRun;
    }
    ++simStepsRun;
  });

  fx.eventBus->EmitEvent<KeyInputEvent>(SDLK_SPACE, static_cast<SDL_Keymod>(SDL_KMOD_NONE), true);
  // 0.055s = 3.3 fixed steps at 60Hz -> executes 3 simulation steps in one frame.
  const int steps = fx.frameLoop->Update(0.055F);
  CheckEq(steps, 3, "0.055s catch-up frame runs 3 fixed sim steps");
  CheckEq(simStepsRun, 3, "Simulation system ran 3 times");
  CheckEq(simPressObserved, 1, "Single KeyInputEvent observed exactly once across 3-step catch-up");
  CheckEq(pressStepIndex, 0, "KeyInputEvent observed on step 0 only");
}

void TestTimeScaleZeroFreezesSimAdvancesPresentation() {
  std::cout << "[FrameLoopTiming: timeScale=0 freezes Simulation while Presentation & on_frame_update advance]\n";
  TimingFixture fx;
  auto& opts = fx.registry.Get<GameConfig>().GetEngineOptions();
  opts.fixedStepDt = 1.0F / 60.0F;
  opts.timeScale = 0.0F;

  auto scriptSys = fx.registry.RegisterSystem<ScriptComponent>(ScriptSystem());
  scriptSys.Func().CreateLuaBindings(fx.lua);
  auto scriptPres = fx.registry.RegisterSystem<ScriptComponent>(ScriptPresentationSystem());
  fx.registry.SetPhase(scriptPres, SystemPhase::Presentation);

  fx.lua.script(R"(
    fixed_calls = 0
    legacy_calls = 0
    frame_calls = 0
    frame_dt_sum = 0
    function on_fixed(self, e, dt) fixed_calls = fixed_calls + 1 end
    function on_legacy(self, e, dt) legacy_calls = legacy_calls + 1 end
    function on_frame(self, e, dt)
      frame_calls = frame_calls + 1
      frame_dt_sum = frame_dt_sum + dt
    end
  )");

  const Entity eFixed = fx.registry.CreateEntity();
  ScriptComponent scFixed;
  scFixed.fixedUpdateFunction = fx.lua["on_fixed"];
  scFixed.frameUpdateFunction = fx.lua["on_frame"];
  fx.registry.AddComponent(eFixed, scFixed);

  const Entity eLegacy = fx.registry.CreateEntity();
  ScriptComponent scLegacy;
  scLegacy.updateFunction = fx.lua["on_legacy"];
  fx.registry.AddComponent(eLegacy, scLegacy);

  int simRuns = 0;
  int presRuns = 0;
  fx.registry.RegisterBulkSystem([&](const ContextFacade&) { ++simRuns; });
  auto pres = fx.registry.RegisterBulkSystem([&](const ContextFacade& ctx) {
    ++presRuns;
    ctx.GetRegistry()->Get<RenderQueue>().EmplaceSquare(0, 0.0F);
  });
  fx.registry.SetPhase(pres, SystemPhase::Presentation);

  // Fixed-step mode with timeScale = 0.0
  for (int i = 0; i < 3; ++i) {
    const int steps = fx.frameLoop->Update(1.0F / 60.0F);
    CheckEq(steps, 0, "timeScale=0 runs 0 sim steps in fixed-step mode");
  }
  CheckEq(simRuns, 0, "Simulation bulk system frozen at timeScale=0");
  CheckEq(fx.lua["fixed_calls"].get<int>(), 0, "on_fixed_update frozen at timeScale=0");
  CheckEq(fx.lua["legacy_calls"].get<int>(), 0, "legacy on_update frozen at timeScale=0");
  CheckEq(presRuns, 3, "Presentation system advanced 3 times at timeScale=0");
  CheckEq(fx.lua["frame_calls"].get<int>(), 3, "on_frame_update advanced 3 times at timeScale=0");
  Check(NearlyEqual(fx.lua["frame_dt_sum"].get<float>(), 3.0F / 60.0F), "on_frame_update received frameDt");
  Check(!fx.registry.Get<RenderQueue>().IsEmpty(), "RenderQueue populated at timeScale=0");

  // Variable-dt mode with timeScale = 0.0
  opts.fixedStepDt = 0.0F;
  const int varSteps = fx.frameLoop->Update(0.02F);
  CheckEq(varSteps, 0, "timeScale=0 runs 0 sim steps in variable-dt mode");
  CheckEq(simRuns, 0, "Simulation stays frozen in variable-dt mode at timeScale=0");
  CheckEq(presRuns, 4, "Presentation advances in variable-dt mode at timeScale=0");
  CheckEq(fx.lua["frame_calls"].get<int>(), 4, "on_frame_update advances in variable-dt mode at timeScale=0");

  // Unfreeze: timeScale = 1.0 resumes Simulation (both on_fixed_update and legacy on_update).
  opts.timeScale = 1.0F;
  const int resumedSteps = fx.frameLoop->Update(0.02F);
  CheckEq(resumedSteps, 1, "Restoring timeScale=1.0 resumes Simulation");
  CheckEq(fx.lua["fixed_calls"].get<int>(), 1, "on_fixed_update runs when timeScale=1.0");
  CheckEq(fx.lua["legacy_calls"].get<int>(), 1, "legacy on_update runs when timeScale=1.0");
}

void TestFastForwardAndRegistryUpdateBitIdentical() {
  std::cout << "[FrameLoopTiming: simSubSteps=8 fast-forward & Registry::Update(dt) bit-identical]\n";
  constexpr float kFixedDt = 1.0F / 60.0F;

  auto setupWorld = [](Registry& reg) -> Entity {
    auto vel = reg.RegisterParallelSystem<PositionComponent, RigidBodyComponent>(VelocityIntegrationSystem());
    auto xform = reg.RegisterBulkSystem<GlobalTransformComponent>(TransformSystem());
    reg.Order(xform).After(vel);
    const Entity e = reg.CreateEntity();
    reg.AddComponent(e, PositionComponent{glm::vec2(12.5F, -7.25F)});
    reg.AddComponent(e, RigidBodyComponent{glm::vec2(137.5F, 42.125F)});
    reg.AddComponent(e, GlobalTransformComponent{});
    return e;
  };

  // World A: FrameLoop with simSubSteps = 8
  TimingFixture fxA;
  auto& optsA = fxA.registry.Get<GameConfig>().GetEngineOptions();
  optsA.simSubSteps = 8;
  optsA.fixedStepDt = kFixedDt;
  const Entity eA = setupWorld(fxA.registry);
  const int steps = fxA.frameLoop->Update(kFixedDt);
  CheckEq(steps, 8, "simSubSteps=8 executes exact 8 steps");

  // World B: 8 sequential Registry::Update(kFixedDt) calls
  Registry regB;
  const Entity eB = setupWorld(regB);
  for (int i = 0; i < 8; ++i) {
    regB.Update(kFixedDt);
  }

  const auto& posA = fxA.registry.GetComponent<PositionComponent>(eA).value;
  const auto& posB = regB.GetComponent<PositionComponent>(eB).value;
  const auto& gA = fxA.registry.GetComponent<GlobalTransformComponent>(eA).position;
  const auto& gB = regB.GetComponent<GlobalTransformComponent>(eB).position;

  const auto floatBitsEq = [](const float a, const float b) -> bool {
    return std::bit_cast<uint32_t>(a) == std::bit_cast<uint32_t>(b);
  };
  Check(floatBitsEq(posA.x, posB.x) && floatBitsEq(posA.y, posB.y),
        "PositionComponent bit-identical between simSubSteps=8 and Update");
  Check(floatBitsEq(gA.x, gB.x) && floatBitsEq(gA.y, gB.y),
        "GlobalTransformComponent bit-identical between simSubSteps=8 and Update");

  // Accumulator resets cleanly on scene swap (ClearUserEntities) and unpause transition.
  optsA.simSubSteps = 1;
  fxA.frameLoop->Update(0.010F);  // builds 10ms in accumulator
  Check(fxA.frameLoop->Accumulator() > 0.005F, "Accumulator holds partial remainder before scene clear");
  fxA.registry.ClearUserEntities();
  fxA.frameLoop->Update(0.0F);
  Check(NearlyEqual(fxA.frameLoop->Accumulator(), 0.0F), "Accumulator resets on scene swap (ClearUserEntities)");

  fxA.frameLoop->Update(0.010F);
  Check(fxA.frameLoop->Accumulator() > 0.005F, "Accumulator holds partial remainder before pause");
  optsA.isPaused = true;
  fxA.frameLoop->Update(0.010F);
  optsA.isPaused = false;
  fxA.frameLoop->Update(0.0F);
  Check(NearlyEqual(fxA.frameLoop->Accumulator(), 0.0F), "Accumulator resets on unpause transition");

  // Verify headless mode with fixedStepDt steps 1 fixed tick per iteration without wall-clock throttling.
  optsA.simSubSteps = 1;
  optsA.fixedStepDt = 1.0F / 60.0F;
  optsA.headless = true;
  const int headlessSteps = fxA.frameLoop->Update(0.001F);
  CheckEq(headlessSteps, 1,
          "Headless mode with fixedStepDt executes 1 fixed tick per iteration without wall throttling");
  optsA.headless = false;
  fxA.registry.ValidateInvariants();
  regB.ValidateInvariants();
}

void TestGameConfigTimingValidation() {
  GameConfig cfg;
  const std::unordered_map<std::string, std::string> validSettings = {
      {"Title", "Test"},      {"StartupScript", "main.lua"}, {"WindowWidth", "1280"},      {"WindowHeight", "720"},
      {"MaxFrameDt", "0.05"}, {"FixedStepDt", "0.0166667"},  {"MaxSimStepsPerFrame", "8"},
  };
  Check(cfg.LoadConfig(validSettings), "LoadConfig accepts valid timing settings");
  Check(NearlyEqual(cfg.GetEngineOptions().maxFrameDt, 0.05F), "MaxFrameDt stores valid value");
  Check(NearlyEqual(cfg.GetEngineOptions().fixedStepDt, 0.0166667F), "FixedStepDt stores valid value");
  CheckEq(cfg.GetEngineOptions().maxSimStepsPerFrame, 8, "MaxSimStepsPerFrame stores valid value");

  const std::unordered_map<std::string, std::string> invalidSettings = {
      {"Title", "Test"},      {"StartupScript", "main.lua"}, {"WindowWidth", "1280"},      {"WindowHeight", "720"},
      {"MaxFrameDt", "-1.0"}, {"FixedStepDt", "-0.01"},      {"MaxSimStepsPerFrame", "0"},
  };
  Check(cfg.LoadConfig(invalidSettings), "LoadConfig handles out-of-range timing settings without failing");
  Check(NearlyEqual(cfg.GetEngineOptions().maxFrameDt, 0.05F), "MaxFrameDt ignores invalid values");
  Check(NearlyEqual(cfg.GetEngineOptions().fixedStepDt, 0.0166667F), "FixedStepDt ignores invalid values");
  CheckEq(cfg.GetEngineOptions().maxSimStepsPerFrame, 8, "MaxSimStepsPerFrame ignores < 1");
}

}  // namespace

OCTARINE_TEST_SUITE(FrameLoopTimingTest) {
  TestDtSpikeClampAndMaxSimSteps();
  TestHighRefreshZeroStepAndEdgeInputPreservation();
  TestMultiStepCatchUpSingleEdgeFire();
  TestTimeScaleZeroFreezesSimAdvancesPresentation();
  TestFastForwardAndRegistryUpdateBitIdentical();
  TestGameConfigTimingValidation();
  return octarine::test::ReportSummary("FrameLoopTimingTest");
}
