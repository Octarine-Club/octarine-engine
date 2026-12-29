#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <sol/sol.hpp>
#include <string>
#include <string_view>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "AssetManager/AssetManager.h"
#include "Components/NameComponent.h"
#include "Components/RigidBodyComponent.h"
#include "Debug/DebugShortcut.h"
#include "Dev/DevListenDispatch.h"
#include "ECS/Registry.h"
#include "EventBus/Event.h"
#include "EventBus/EventBus.h"
#include "Events/GamepadButtonEvent.h"
#include "Events/KeyInputEvent.h"
#include "Events/MouseInputEvent.h"
#include "Events/MouseWheelEvent.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "General/Logger.h"
#include "Lua/HotReload/ScriptHotReload.h"
#include "Systems/InputRecorder.h"
#include "Systems/InputSystem.h"

namespace {

constexpr std::size_t kMaxInputBytes = 32 * 1024;
constexpr int kLuaInstructionLimit = 2000;

void LuaTimeoutHook(lua_State* L, lua_Debug* /*ar*/) { luaL_error(L, "fuzz instruction limit exceeded"); }

void ConfigureSandboxedLua(sol::state& lua) {
  lua.open_libraries(sol::lib::base, sol::lib::table, sol::lib::math, sol::lib::string);
  lua["dofile"] = sol::lua_nil;
  lua["loadfile"] = sol::lua_nil;
  lua["load"] = sol::lua_nil;
  lua["collectgarbage"] = sol::lua_nil;
  lua_sethook(lua.lua_state(), &LuaTimeoutHook, LUA_MASKCOUNT, kLuaInstructionLimit);
}

std::string TempDirPath() {
  static const std::string dir = []() {
    std::error_code ec;
    const auto base = std::filesystem::temp_directory_path(ec);
    const auto pid =
#if !defined(_WIN32)
        static_cast<unsigned long long>(::getpid());
#else
        0ULL;
#endif
    const auto path = base / ("octarine_fuzz_dev_input_" + std::to_string(pid));
    std::filesystem::create_directories(path / "project", ec);
    return path.string();
  }();
  return dir;
}

// Mode 0: InputRecorder raw Deserialize + Serialize round-trip + bounded playback
void FuzzInputRecorderDeserialize(const uint8_t* data, std::size_t size) {
  const std::vector<std::uint8_t> raw(data, data + size);
  InputRecorder rec;
  if (!rec.Deserialize(raw)) {
    return;
  }

  const auto reserialized = rec.Serialize();
  InputRecorder rec2;
  const bool ok2 = rec2.Deserialize(reserialized);
  assert(ok2);
  assert(rec2.GetEventCount() == rec.GetEventCount());
  assert(rec2.GetTotalTicks() == rec.GetTotalTicks());
  assert(rec2.GetMetadata().seed == rec.GetMetadata().seed);
  assert(rec2.GetMetadata().initialScene == rec.GetMetadata().initialScene);

  if (rec.GetTotalTicks() <= 128 && rec.GetEventCount() <= 128) {
    const std::string replayPath = TempDirPath() + "/deser.ocrp";
    if (rec.SaveToFile(replayPath) && rec2.StartPlayback(replayPath)) {
      auto bus = std::make_unique<EventBus>();
      InputSystem input;
      input.SubscribeToEvents(bus, nullptr);
      for (std::uint64_t t = 0; t <= rec2.GetTotalTicks() + 2 && rec2.IsPlayingBack(); ++t) {
        if (!rec2.ApplyTickInputs(*bus, &input)) {
          break;
        }
        rec2.AdvanceTick();
      }
      rec2.StopPlayback(&input);
    }
  }
}

// Mode 1: InputRecorder stateful Record -> Serialize -> Playback model-checker + Registry::Ensure + error edges
void FuzzInputRecorderStateful(const uint8_t* data, std::size_t size) {
  if (size < 4) return;
  Registry reg;
  InputRecorder& rec = InputRecorder::Ensure(reg);
  assert(&InputRecorder::Ensure(reg) == &rec);
  assert(!rec.StartRecording(""));
  assert(!rec.StopRecording());
  assert(!rec.SaveToFile(""));
  assert(!rec.LoadFromFile(""));
  assert(!rec.LoadFromFile(TempDirPath() + "/nonexistent_replay.ocrp"));

  const std::string replayPath = TempDirPath() + "/stateful.ocrp";
  InputRecorder::ReplayMetadata meta{};
  meta.seed = static_cast<std::uint32_t>(data[0]);
  meta.fixedStepDt = 1.0f / 60.0f;
  meta.initialScene = "main";
  assert(rec.StartRecording(replayPath, meta));

  std::size_t expectedNonAxisEvents = 0;
  std::size_t expectedTotalEvents = 0;
  std::size_t pos = 1;
  while (pos < size && expectedTotalEvents < 64 && rec.GetTick() < 64) {
    const uint8_t op = data[pos++] % 7U;
    const uint8_t a = pos < size ? data[pos++] : 0U;
    const uint8_t b = pos < size ? data[pos++] : 0U;
    switch (op) {
      case 0:
        rec.RecordKey(static_cast<SDL_Scancode>(a % SDL_SCANCODE_COUNT), static_cast<SDL_Keycode>(b),
                      static_cast<SDL_Keymod>(a & 0x03U), (b & 1U) != 0U);
        ++expectedNonAxisEvents;
        ++expectedTotalEvents;
        break;
      case 1:
        rec.RecordMouseButton((a % 5U) + 1U, static_cast<float>(a), static_cast<float>(b), (b & 1U) != 0U);
        ++expectedNonAxisEvents;
        ++expectedTotalEvents;
        break;
      case 2:
        rec.RecordMouseMotion(static_cast<float>(a), static_cast<float>(b));
        ++expectedNonAxisEvents;
        ++expectedTotalEvents;
        break;
      case 3:
        rec.RecordMouseWheel(static_cast<float>(static_cast<int8_t>(a)), static_cast<float>(static_cast<int8_t>(b)));
        ++expectedNonAxisEvents;
        ++expectedTotalEvents;
        break;
      case 4:
        rec.RecordGamepadButton(static_cast<SDL_JoystickID>(a), static_cast<SDL_GamepadButton>(b % 20U),
                                (a & 1U) != 0U);
        ++expectedNonAxisEvents;
        ++expectedTotalEvents;
        break;
      case 5:
        rec.RecordGamepadAxis(static_cast<SDL_GamepadAxis>(a % SDL_GAMEPAD_AXIS_COUNT),
                              (static_cast<float>(b) / 127.5f) - 1.0f);
        ++expectedTotalEvents;
        break;
      case 6:
        rec.AdvanceTick();
        break;
    }
  }

  assert(rec.StopRecording());
  assert(rec.GetEventCount() == expectedTotalEvents);

  InputRecorder player;
  assert(player.StartPlayback(replayPath));
  assert(player.GetEventCount() == expectedTotalEvents);
  assert(player.GetTotalTicks() == rec.GetTotalTicks());

  struct Counter {
    std::size_t count = 0;
    void OnKey(const KeyInputEvent&) { ++count; }
    void OnMouse(const MouseInputEvent&) { ++count; }
    void OnWheel(const MouseWheelEvent&) { ++count; }
    void OnPad(const GamepadButtonEvent&) { ++count; }
  } counter;

  EventBus bus;
  auto h1 = bus.SubscribeEvent<Counter, KeyInputEvent>(&counter, &Counter::OnKey);
  auto h2 = bus.SubscribeEvent<Counter, MouseInputEvent>(&counter, &Counter::OnMouse);
  auto h3 = bus.SubscribeEvent<Counter, MouseWheelEvent>(&counter, &Counter::OnWheel);
  auto h4 = bus.SubscribeEvent<Counter, GamepadButtonEvent>(&counter, &Counter::OnPad);

  InputSystem input;
  for (std::uint64_t t = 0; t <= player.GetTotalTicks() + 1; ++t) {
    const bool active = player.ApplyTickInputs(bus, &input);
    if (!active) break;
    player.AdvanceTick();
  }
  assert(!player.IsPlayingBack());
  assert(counter.count == expectedNonAxisEvents);
}

// Mode 2: EventBus stateful + re-entrant model-checker
struct FuzzEventA : public Event {
  int value = 0;
  explicit FuzzEventA(int v) : value(v) {}
};

struct FuzzEventB : public Event {
  int value = 0;
  explicit FuzzEventB(int v) : value(v) {}
};

struct EbHarness;
struct EbSlot {
  EbHarness* harness = nullptr;
  std::size_t index = 0;
  EventBus::SubscriptionHandle handle{};
  bool expectedActive = false;
  uint8_t reentrantAction = 0;
  std::size_t targetSlot = 0;
  std::size_t calls = 0;

  void OnA(FuzzEventA& ev);
  void OnAConst(const FuzzEventA& ev);
  void OnB(const FuzzEventB& ev);
};

struct EbHarness {
  static constexpr std::size_t kMaxSlots = 8;
  std::unique_ptr<EventBus> bus = std::make_unique<EventBus>();
  std::array<EbSlot, kMaxSlots> slots{};
  int depth = 0;

  EbHarness() {
    for (std::size_t i = 0; i < kMaxSlots; ++i) {
      slots[i].harness = this;
      slots[i].index = i;
    }
  }

  void RunReentrant(EbSlot& self) {
    if (depth > 2 || !bus) return;
    const uint8_t act = self.reentrantAction;
    self.reentrantAction = 0;
    ++depth;
    if (act == 1) {
      self.handle.Reset();
      self.expectedActive = false;
    } else if (act == 2) {
      auto& tgt = slots[self.targetSlot % kMaxSlots];
      tgt.handle.Reset();
      tgt.expectedActive = false;
    } else if (act == 3) {
      auto& tgt = slots[self.targetSlot % kMaxSlots];
      tgt.handle = bus->SubscribeEvent<EbSlot, FuzzEventA>(&tgt, &EbSlot::OnA);
      tgt.expectedActive = true;
    } else if (act == 4) {
      bus->EmitEvent<FuzzEventB>(123);
    } else if (act == 5) {
      bus.reset();
      for (auto& s : slots) s.expectedActive = false;
    }
    --depth;
  }
};

void EbSlot::OnA(FuzzEventA& ev) {
  ++calls;
  ev.value += 1;
  harness->RunReentrant(*this);
}

void EbSlot::OnAConst(const FuzzEventA& /*ev*/) {
  ++calls;
  harness->RunReentrant(*this);
}

void EbSlot::OnB(const FuzzEventB& /*ev*/) { ++calls; }

void FuzzEventBusReal(const uint8_t* data, std::size_t size) {
  if (size < 2) return;
  EbHarness h;
  std::size_t pos = 0;
  std::size_t ops = 0;
  while (pos + 2 <= size && ops < 48) {
    ++ops;
    const uint8_t op = data[pos++] % 7U;
    const uint8_t arg = data[pos++];
    const std::size_t idx = arg % EbHarness::kMaxSlots;
    const std::size_t other = (arg >> 3U) % EbHarness::kMaxSlots;

    if (!h.bus && op != 6) {
      h.bus = std::make_unique<EventBus>();
    }

    switch (op) {
      case 0:
        h.slots[idx].handle = h.bus->SubscribeEvent<EbSlot, FuzzEventA>(&h.slots[idx], &EbSlot::OnA);
        h.slots[idx].expectedActive = true;
        h.slots[idx].reentrantAction = (arg >> 4U) % 6U;
        h.slots[idx].targetSlot = other;
        break;
      case 1:
        h.slots[idx].handle = h.bus->SubscribeEvent<EbSlot, FuzzEventA>(&h.slots[idx], &EbSlot::OnAConst);
        h.slots[idx].expectedActive = true;
        h.slots[idx].reentrantAction = (arg >> 4U) % 6U;
        h.slots[idx].targetSlot = other;
        break;
      case 2:
        h.slots[idx].handle = h.bus->SubscribeEvent<EbSlot, FuzzEventB>(&h.slots[idx], &EbSlot::OnB);
        h.slots[idx].expectedActive = true;
        h.slots[idx].reentrantAction = 0;
        break;
      case 3:
        h.slots[idx].handle.Reset();
        h.slots[idx].expectedActive = false;
        assert(!h.slots[idx].handle.Active());
        break;
      case 4:
        if (idx != other) {
          h.slots[idx].handle = std::move(h.slots[other].handle);
          h.slots[idx].expectedActive = h.slots[other].expectedActive;
          h.slots[other].expectedActive = false;
          assert(!h.slots[other].handle.Active());
        }
        break;
      case 5:
        h.bus->EmitEvent<FuzzEventA>(static_cast<int>(arg));
        break;
      case 6:
        h.bus.reset();
        for (auto& s : h.slots) {
          assert(!s.handle.Active());
          s.expectedActive = false;
        }
        break;
    }
  }
}

// Mode 3: DevListenDispatch & DebugShortcut
void FuzzDevDispatchAndShortcut(const uint8_t* data, std::size_t size) {
  if (size < 2) return;

  if ((data[0] & 0x01U) == 0U) {
    const std::string_view spec(reinterpret_cast<const char*>(data + 1), size - 1);
    const auto parsed = octarine::debug::ParseDebugShortcut(spec);

    SDL_KeyboardEvent ev{};
    ev.key = parsed.key;
    ev.scancode = parsed.scancode;
    ev.mod = 0;
    if (parsed.ctrl) ev.mod |= SDL_KMOD_CTRL;
    if (parsed.shift) ev.mod |= SDL_KMOD_SHIFT;
    if (parsed.alt) ev.mod |= SDL_KMOD_ALT;

    ev.repeat = true;
    assert(!octarine::debug::MatchesDebugShortcut(ev, parsed));

    ev.repeat = false;
    if (!parsed.valid) {
      assert(!octarine::debug::MatchesDebugShortcut(ev, parsed));
    } else if (parsed.key != SDLK_UNKNOWN || parsed.scancode != SDL_SCANCODE_UNKNOWN) {
      assert(octarine::debug::MatchesDebugShortcut(ev, parsed));
    }
    return;
  }

#ifndef OCTARINE_SHIPPED
  const std::string rootDir = TempDirPath();
  const std::string projectDir = rootDir + "/project";
  const std::string escapeProbe = rootDir + "/escaped_probe.txt";
  std::error_code ec;
  std::filesystem::remove(escapeProbe, ec);

  Registry registry;
  static constexpr const char kMinimalIni[] = "GameTitle=Fuzz\nStartupScript=main.lua\nBaseWidth=320\nBaseHeight=180\n";
  GameConfig cfg;
  if (SDL_IOStream* cfgIo = SDL_IOFromConstMem(kMinimalIni, sizeof(kMinimalIni) - 1)) {
    (void)cfg.LoadConfigFromStream(cfgIo, projectDir);
  }
  AssetManager am;
  am.LoadGameConfig(cfg);
  registry.Set<AssetManager>(std::move(am));
  registry.Set<EngineContext>(EngineContext{});
  registry.Set<ScriptHotReload>(ScriptHotReload{});
  registry.Set<octarine::LuaScriptHotReloadTracker>(octarine::LuaScriptHotReloadTracker{});

  const Entity e = registry.CreateEntity();
  registry.AddComponent<NameComponent>(e, NameComponent{"fuzz_entity"});
  registry.AddComponent<RigidBodyComponent>(e, RigidBodyComponent{glm::vec2(1.0f, 2.0f)});
  registry.Update(0.016f);

  sol::state lua;
  ConfigureSandboxedLua(lua);

  auto handler = octarine::dev::MakeEngineCommandHandler(registry, lua, nullptr);

  static constexpr octarine::dev::OpCode kOps[] = {
      octarine::dev::OpCode::EvalLua,   octarine::dev::OpCode::ReloadScene, octarine::dev::OpCode::PushScript,
      octarine::dev::OpCode::PushAsset, octarine::dev::OpCode::Step,        octarine::dev::OpCode::Pause,
      octarine::dev::OpCode::Inspect,   octarine::dev::OpCode::Capture,     static_cast<octarine::dev::OpCode>(999),
  };

  const octarine::dev::OpCode op = kOps[(data[0] >> 1U) % (sizeof(kOps) / sizeof(kOps[0]))];
  std::vector<char> body(reinterpret_cast<const char*>(data + 1), reinterpret_cast<const char*>(data + size));

  if (op == octarine::dev::OpCode::PushScript || op == octarine::dev::OpCode::PushAsset) {
    const uint8_t pathKind = (size > 1) ? (data[1] % 5U) : 0U;
    std::string chosenPath;
    if (pathKind == 0) {
      chosenPath = "scripts/fuzz_pushed.lua";
    } else if (pathKind == 1) {
      chosenPath = "../escaped_probe.txt";
    } else if (pathKind == 2) {
      chosenPath = escapeProbe;
    } else if (pathKind == 3) {
      chosenPath = "";
    } else {
      if (body.size() >= 5 && body[4] == '/') {
        body[4] = 'x';
      }
    }
    if (pathKind < 4) {
      const uint32_t plen = static_cast<uint32_t>(chosenPath.size());
      std::vector<char> framed(sizeof(plen) + plen + std::min<std::size_t>(body.size(), 64));
      std::memcpy(framed.data(), &plen, sizeof(plen));
      std::memcpy(framed.data() + sizeof(plen), chosenPath.data(), plen);
      if (!body.empty()) {
        std::memcpy(framed.data() + sizeof(plen) + plen, body.data(), std::min<std::size_t>(body.size(), 64));
      }
      body = std::move(framed);
    }
  }

  std::uint32_t replyOp = 0;
  std::string replyBody;
  handler(op, body, replyOp, replyBody);

  assert(!std::filesystem::exists(escapeProbe, ec));
#endif
}

}  // namespace

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/) {
  Logger::Init();
  Logger::SetLevel("off");
  Logger::SetStdoutLevel("off");
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, std::size_t size) {
  if (size < 2 || size > kMaxInputBytes) {
    return 0;
  }

  switch (data[0] % 4U) {
    case 0:
      FuzzInputRecorderDeserialize(data + 1, size - 1);
      break;
    case 1:
      FuzzInputRecorderStateful(data + 1, size - 1);
      break;
    case 2:
      FuzzEventBusReal(data + 1, size - 1);
      break;
    case 3:
      FuzzDevDispatchAndShortcut(data + 1, size - 1);
      break;
  }
  return 0;
}
