// Deterministic regression tests for bugs discovered during headless subsystem fuzzing
// (SceneAssetScanner, EventBus, DevListenDispatch, AssetCatalog, AssetPak,
// SaveEnvelope, Crypto, InputRecorder, ShaderReflection).

#include <SDL3/SDL.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <sol/sol.hpp>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "AssetManager/AssetCatalog.h"
#include "AssetManager/AssetManager.h"
#include "AssetManager/SceneAssetScanner.h"
#include "Components/RigidBodyComponent.h"
#include "ECS/Registry.h"
#include "EventBus/Event.h"
#include "EventBus/EventBus.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "Renderer/ShaderReflection.h"
#include "Systems/InputRecorder.h"
#include "Systems/InputSystem.h"
#include "TestHarness.h"

#ifndef OCTARINE_SHIPPED
#include "Dev/DevListenDispatch.h"
#endif

namespace {

using octarine::test::Check;
using octarine::test::CheckEq;

struct ReentrantPingEvent : public Event {
  int value = 0;
  explicit ReentrantPingEvent(int v = 0) : value(v) {}
};

void TestSceneAssetScannerCyclicHierarchy() {
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table);
  const sol::protected_function_result res = lua.safe_script(R"(
    local a = { name = "A", components = { sprite = { texture_asset_id = "tex_a" } } }
    local b = { name = "B", components = { sprite = { texture_asset_id = "tex_b" } } }
    a.entities = { b }
    b.entities = { a }
    return { entities = { a } }
  )");
  Check(res.valid(), "SceneAssetScanner cyclic Lua fixture loads");
  if (!res.valid()) return;

  const sol::table scene = res[0];
  const auto refs = SceneAssetScanner::CollectRefs(scene);
  const auto ids = SceneAssetScanner::Collect(scene);
  CheckEq(ids.size(), std::size_t{2}, "SceneAssetScanner terminates on cyclic entities and collects both unique ids");
  Check(ids.contains("tex_a") && ids.contains("tex_b"), "SceneAssetScanner collected tex_a and tex_b from cycle");
  Check(refs.size() == 2, "SceneAssetScanner visits each cyclic entity node once");
}

void TestEventBusReentrantUnsubscribeAndDestroy() {
  // Case 1: listener unsubscribes itself and a later sibling during EmitEvent.
  {
    EventBus bus;
    struct SelfAndPeerUnsub {
      EventBus::SubscriptionHandle* selfHandle = nullptr;
      EventBus::SubscriptionHandle* peerHandle = nullptr;
      int calls = 0;
      void OnPing(ReentrantPingEvent&) {
        ++calls;
        if (selfHandle != nullptr) selfHandle->Reset();
        if (peerHandle != nullptr) peerHandle->Reset();
      }
    };

    SelfAndPeerUnsub first;
    SelfAndPeerUnsub second;
    SelfAndPeerUnsub third;

    auto h1 = bus.SubscribeEvent<SelfAndPeerUnsub, ReentrantPingEvent>(&first, &SelfAndPeerUnsub::OnPing);
    auto h2 = bus.SubscribeEvent<SelfAndPeerUnsub, ReentrantPingEvent>(&second, &SelfAndPeerUnsub::OnPing);
    auto h3 = bus.SubscribeEvent<SelfAndPeerUnsub, ReentrantPingEvent>(&third, &SelfAndPeerUnsub::OnPing);

    first.selfHandle = &h1;
    first.peerHandle = &h2;

    bus.EmitEvent<ReentrantPingEvent>(42);
    CheckEq(first.calls, 1, "EventBus re-entrant self-unsubscribing listener called once");
    CheckEq(second.calls, 0, "EventBus peer unsubscribed during emit is not invoked");
    CheckEq(third.calls, 1, "EventBus surviving sibling after re-entrant unsubscribe still invoked");
    Check(!h1.Active() && !h2.Active() && h3.Active(), "EventBus handle active states match after re-entrant unsub");

    bus.EmitEvent<ReentrantPingEvent>(43);
    CheckEq(first.calls, 1, "EventBus unsubscribed first listener not called on next emit");
    CheckEq(third.calls, 2, "EventBus surviving listener called on next emit");
  }

  // Case 2: listener subscribes a new handler during EmitEvent (must not infinite-loop or fire same emit).
  {
    EventBus bus;
    struct ReentrantSub {
      EventBus* busPtr = nullptr;
      EventBus::SubscriptionHandle spawned{};
      int calls = 0;
      void OnPing(ReentrantPingEvent&) {
        ++calls;
        if (calls == 1 && busPtr != nullptr) {
          spawned = busPtr->SubscribeEvent<ReentrantSub, ReentrantPingEvent>(this, &ReentrantSub::OnPing);
        }
      }
    };

    ReentrantSub listener{&bus};
    auto h = bus.SubscribeEvent<ReentrantSub, ReentrantPingEvent>(&listener, &ReentrantSub::OnPing);
    bus.EmitEvent<ReentrantPingEvent>(1);
    CheckEq(listener.calls, 1, "EventBus listener added during EmitEvent does not fire during same emit");
    bus.EmitEvent<ReentrantPingEvent>(2);
    CheckEq(listener.calls, 3, "EventBus newly added listener fires on subsequent emit");
  }

  // Case 3: listener destroys the EventBus during EmitEvent.
  {
    auto bus = std::make_unique<EventBus>();
    struct BusDestroyer {
      std::unique_ptr<EventBus>* busPtr = nullptr;
      int calls = 0;
      void OnPing(ReentrantPingEvent&) {
        ++calls;
        if (busPtr != nullptr) busPtr->reset();
      }
    };
    struct AfterDestroy {
      int calls = 0;
      void OnPing(ReentrantPingEvent&) { ++calls; }
    };

    BusDestroyer destroyer{&bus};
    AfterDestroy sibling;
    auto h1 = bus->SubscribeEvent<BusDestroyer, ReentrantPingEvent>(&destroyer, &BusDestroyer::OnPing);
    auto h2 = bus->SubscribeEvent<AfterDestroy, ReentrantPingEvent>(&sibling, &AfterDestroy::OnPing);

    bus->EmitEvent<ReentrantPingEvent>(99);
    CheckEq(destroyer.calls, 1, "EventBus destroyer listener fired once without UAF");
    Check(bus == nullptr, "EventBus was destroyed inside callback");
    Check(!h1.Active() && !h2.Active(), "EventBus handles report inactive after in-callback bus destruction");
  }

  // Case 4: noexcept SubscriptionHandle::Reset and nested re-entrant emit + move-assign unsubscribe.
  {
    EventBus bus;
    struct NestedMutator {
      EventBus* busPtr = nullptr;
      EventBus::SubscriptionHandle* selfHandle = nullptr;
      EventBus::SubscriptionHandle* victimHandle = nullptr;
      EventBus::SubscriptionHandle* replacementHandle = nullptr;
      int calls = 0;
      void OnPing(ReentrantPingEvent& e) {
        ++calls;
        if (e.value == 1) {
          if (selfHandle != nullptr) selfHandle->Reset();
          if (victimHandle != nullptr && replacementHandle != nullptr) {
            *victimHandle = std::move(*replacementHandle);
          }
          if (busPtr != nullptr) {
            busPtr->EmitEvent<ReentrantPingEvent>(2);
          }
        }
      }
    };
    struct Counter {
      int calls = 0;
      void OnPing(ReentrantPingEvent&) { ++calls; }
    };

    NestedMutator mutator{&bus};
    Counter victim;
    Counter replacement;

    auto hMut = bus.SubscribeEvent<NestedMutator, ReentrantPingEvent>(&mutator, &NestedMutator::OnPing);
    auto hVictim = bus.SubscribeEvent<Counter, ReentrantPingEvent>(&victim, &Counter::OnPing);
    auto hReplacement = bus.SubscribeEvent<Counter, ReentrantPingEvent>(&replacement, &Counter::OnPing);

    Check(noexcept(hMut.Reset()), "EventBus::SubscriptionHandle::Reset is noexcept");
    Check(noexcept(hVictim = std::move(hReplacement)), "EventBus::SubscriptionHandle move-assignment is noexcept");

    mutator.selfHandle = &hMut;
    mutator.victimHandle = &hVictim;
    mutator.replacementHandle = &hReplacement;

    bus.EmitEvent<ReentrantPingEvent>(1);
    CheckEq(mutator.calls, 1, "EventBus self-unsubscribed handler not re-entered during nested emit");
    CheckEq(victim.calls, 0, "EventBus move-overwritten peer skipped in nested and outer emit");
    CheckEq(replacement.calls, 2, "EventBus surviving moved handler fires in both nested and outer emit");
    Check(!hMut.Active() && hVictim.Active() && !hReplacement.Active(),
          "EventBus handle active states reflect reset and move-assignment");

    bus.EmitEvent<ReentrantPingEvent>(3);
    CheckEq(mutator.calls, 1, "EventBus compacted self-unsubscribed handler stays removed");
    CheckEq(victim.calls, 0, "EventBus compacted overwritten peer stays removed");
    CheckEq(replacement.calls, 3, "EventBus moved replacement handler remains subscribed after compaction");
  }
}

#ifndef OCTARINE_SHIPPED
void TestDevListenDispatchSandboxEscape() {
  namespace fs = std::filesystem;
  std::error_code ec;
  const auto pid =
#if !defined(_WIN32)
      static_cast<unsigned long long>(::getpid());
#else
      0ULL;
#endif
  const fs::path tempRoot = fs::temp_directory_path(ec) / ("octarine_dev_dispatch_reg_" + std::to_string(pid));
  const fs::path projectDir = tempRoot / "project";
  const fs::path escapedFile = tempRoot / "escaped.lua";
  fs::remove_all(tempRoot, ec);
  fs::create_directories(projectDir, ec);

  Registry registry;
  static constexpr const char kIni[] = "GameTitle=RegTest\nStartupScript=main.lua\nBaseWidth=320\nBaseHeight=180\n";
  GameConfig cfg;
  if (SDL_IOStream* cfgIo = SDL_IOFromConstMem(kIni, sizeof(kIni) - 1)) {
    (void)cfg.LoadConfigFromStream(cfgIo, projectDir.string());
  }
  AssetManager am;
  am.LoadGameConfig(cfg);
  registry.Set<AssetManager>(std::move(am));
  registry.Set<EngineContext>(EngineContext{});

  sol::state lua;
  lua.open_libraries(sol::lib::base);
  auto handler = octarine::dev::MakeEngineCommandHandler(registry, lua, nullptr);

  auto makePushBody = [](const std::string& path, const std::string& content) {
    const auto plen = static_cast<std::uint32_t>(path.size());
    std::vector<char> body(sizeof(plen) + plen + content.size());
    std::memcpy(body.data(), &plen, sizeof(plen));
    std::memcpy(body.data() + sizeof(plen), path.data(), plen);
    std::memcpy(body.data() + sizeof(plen) + plen, content.data(), content.size());
    return body;
  };

  // Attempt 1: absolute path outside projectDir via PushScript
  {
    std::uint32_t replyOp = 0;
    std::string replyBody;
    handler(octarine::dev::OpCode::PushScript, makePushBody(escapedFile.string(), "return 1"), replyOp, replyBody);
    Check(!replyBody.empty() && replyBody[0] == '\0',
          "DevListenDispatch PushScript rejects absolute path outside project root");
    Check(!fs::exists(escapedFile, ec), "DevListenDispatch PushScript did not create escaped file");
  }

  // Attempt 2: relative traversal via PushAsset
  {
    std::uint32_t replyOp = 0;
    std::string replyBody;
    handler(octarine::dev::OpCode::PushAsset, makePushBody("../escaped.lua", "bad"), replyOp, replyBody);
    Check(!replyBody.empty() && replyBody[0] == '\0', "DevListenDispatch PushAsset rejects ../ traversal path");
    Check(!fs::exists(escapedFile, ec), "DevListenDispatch PushAsset did not create escaped file");
  }

  // Attempt 3: valid relative path inside projectDir succeeds
  {
    std::uint32_t replyOp = 0;
    std::string replyBody;
    handler(octarine::dev::OpCode::PushScript, makePushBody("scripts/ok.lua", "return 7"), replyOp, replyBody);
    Check(!replyBody.empty() && replyBody[0] == '\1', "DevListenDispatch PushScript allows relative path in project");
    Check(fs::exists(projectDir / "scripts" / "ok.lua", ec),
          "DevListenDispatch PushScript wrote valid project-relative file");
  }

  fs::remove_all(tempRoot, ec);
}
#endif

void TestInputRecorderOutOfRangeEnumValidation() {
  // Craft an OCRP v1 replay with an out-of-range SDL_GamepadButton (255) and out-of-range SDL_Scancode (24576).
  auto buildReplay = [](std::uint8_t evType, const std::vector<std::uint8_t>& payload) {
    std::vector<std::uint8_t> out = {'O', 'C', 'R', 'P'};
    auto pushU16 = [&](std::uint16_t v) {
      out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
      out.push_back(static_cast<std::uint8_t>((static_cast<unsigned int>(v) >> 8U) & 0xFFU));
    };
    auto pushU32 = [&](std::uint32_t v) {
      for (unsigned i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>((v >> (i * 8U)) & 0xFFU));
    };
    auto pushU64 = [&](std::uint64_t v) {
      for (unsigned i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>((v >> (i * 8U)) & 0xFFU));
    };
    pushU32(1);            // version
    pushU32(42);           // seed
    pushU32(0x3C888889U);  // fixedStepDt (~1/60)
    pushU64(1);            // totalTicks
    pushU16(4);            // sceneLen
    out.insert(out.end(), {'m', 'a', 'i', 'n'});
    pushU32(1);  // eventCount
    pushU64(0);  // tick 0
    out.push_back(evType);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
  };

  // Out-of-range SDL_GamepadButton (255)
  {
    const auto badBtn = buildReplay(static_cast<std::uint8_t>(InputRecorder::ReplayEventType::GamepadButtonDown),
                                    {0x01, 0x00, 0x00, 0x00, 0xFF});
    InputRecorder rec;
    Check(!rec.Deserialize(badBtn), "InputRecorder rejects out-of-range SDL_GamepadButton in OCRP stream");
  }

  // Out-of-range SDL_Scancode (24576 = 0x6000)
  {
    const auto badKey = buildReplay(static_cast<std::uint8_t>(InputRecorder::ReplayEventType::KeyDown),
                                    {0x00, 0x60, 0x00, 0x00, 0x61, 0x00, 0x00, 0x00});
    InputRecorder rec;
    Check(!rec.Deserialize(badKey), "InputRecorder rejects out-of-range SDL_Scancode in OCRP stream");
  }

  // Out-of-range SDL_GamepadAxis (255)
  {
    const auto badAxis = buildReplay(static_cast<std::uint8_t>(InputRecorder::ReplayEventType::GamepadAxis),
                                     {0xFF, 0x00, 0x00, 0x00, 0x00});
    InputRecorder rec;
    Check(!rec.Deserialize(badAxis), "InputRecorder rejects out-of-range SDL_GamepadAxis in OCRP stream");
  }

  // Corrupt SDLK_SCANCODE_MASK keycode (0xCECECECE with scancode=0) that makes SDL_GetScancodeFromKey return invalid
  // enum
  {
    const auto badKeycode = buildReplay(static_cast<std::uint8_t>(InputRecorder::ReplayEventType::KeyDown),
                                        {0x00, 0x00, 0x00, 0x00, 0xCE, 0xCE, 0xCE, 0xCE});
    InputRecorder rec;
    Check(!rec.Deserialize(badKeycode), "InputRecorder rejects corrupt SDLK_SCANCODE_MASK keycode in OCRP stream");
  }
}

void TestAssetCatalogWriteManifestExtremeFloats() {
  namespace fs = std::filesystem;
  std::error_code ec;
  const auto pid =
#if !defined(_WIN32)
      static_cast<unsigned long long>(::getpid());
#else
      0ULL;
#endif
  const fs::path tempRoot = fs::temp_directory_path(ec) / ("octarine_catalog_float_reg_" + std::to_string(pid));
  fs::create_directories(tempRoot, ec);

  AssetCatalog catalog;
  {
    CatalogEntry f1{};
    f1.type = AssetType::Font;
    f1.id = "huge_font";
    f1.fullPath = (tempRoot / "a.ttf").string();
    f1.fontSize = 1.0e30F;
    catalog.InsertOrReplace(std::move(f1));
  }
  {
    CatalogEntry f2{};
    f2.type = AssetType::Font;
    f2.id = "inf_font";
    f2.fullPath = (tempRoot / "b.ttf").string();
    f2.fontSize = std::numeric_limits<float>::infinity();
    catalog.InsertOrReplace(std::move(f2));
  }
  {
    CatalogEntry t1{};
    t1.type = AssetType::Texture;
    t1.id = "extreme_tex";
    t1.fullPath = (tempRoot / "t.png").string();
    t1.atlasSlice =
        SDL_FRect{1.0e30F, -1.0e30F, std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()};
    catalog.InsertOrReplace(std::move(t1));
  }

  const fs::path manifestPath = tempRoot / "asset_manifest.lua";
  Check(catalog.WriteManifest(manifestPath.string(), tempRoot.string()),
        "AssetCatalog::WriteManifest succeeds on extreme/non-finite floats without UB");

  sol::state lua;
  lua.open_libraries(sol::lib::base);
  AssetCatalog reloaded;
  Check(reloaded.LoadManifest(manifestPath.string(), lua, tempRoot.string()),
        "AssetCatalog::LoadManifest reloads manifest emitted from extreme floats");
  CheckEq(reloaded.Size(), std::size_t{3}, "AssetCatalog round-trip preserved all 3 entries");

  fs::remove_all(tempRoot, ec);
}

void TestAssetCatalogManifestNonStringKey() {
  // Repro from merged 120s soak (fuzz_shader_reflection + SOL_ALL_SAFETIES_ON=1):
  // Numeric/non-string manifest table keys previously called key.as<std::string>() without
  // checking key.is<std::string>(), triggering an uncaught sol::type_panic_c_str abort.
  sol::state lua;
  lua.open_libraries(sol::lib::base);
  const std::string badManifest = "return { { type = \"\" }, valid_id = { type = \"texture\", file = \"a.png\" } }\n";
  SDL_IOStream* io = SDL_IOFromConstMem(badManifest.data(), badManifest.size());
  Check(io != nullptr, "SDL_IOFromConstMem created stream for malformed manifest");
  AssetCatalog catalog;
  const bool ok = catalog.LoadManifestFromStream(io, lua, ".", "non_string_key_manifest.lua");
  Check(!ok, "AssetCatalog::LoadManifestFromStream flags malformed non-string key cleanly");
  CheckEq(catalog.Size(), std::size_t{1}, "AssetCatalog keeps valid sibling entry while skipping non-string key");
}

void TestShaderReflectionHugeFloatFieldNoUb() {
  // Malformed .shader.json with huge/negative floats in uint32 fields must not trigger
  // double-to-unsigned-int float-cast-overflow UB inside nlohmann::json::value().
  const std::string json = R"({
    "schema_version": 1,
    "name": "bad_floats",
    "resources": {
      "num_samplers": 6.66667e+68,
      "num_storage_textures": -1.5,
      "num_storage_buffers": 1e30,
      "num_uniform_buffers": 1
    },
    "samplers": [
      { "name": "u_s", "binding": 1e40, "extra_slot": -5.0, "role": "extra" }
    ],
    "uniform_buffers": [
      {
        "binding": 0,
        "size": 1e50,
        "fields": [
          { "name": "f", "type": "float", "offset": 1e30, "size": 6.66667e+68 }
        ]
      }
    ]
  })";
  ShaderReflection refl{};
  std::string err{};
  (void)ParseShaderReflectionJson(json, refl, &err);
  Check(true, "ParseShaderReflectionJson handles huge/negative floats without float-cast-overflow UB");
}

#ifndef OCTARINE_SHIPPED
void TestDevListenDispatchInspectNonFiniteScaleNoUb() {
  Registry registry;
  const Entity e = registry.CreateEntity();
  registry.AddComponent<RigidBodyComponent>(e, RigidBodyComponent{glm::vec2(10.5f, -3.25f)});
  registry.Update(0.016f);

  sol::state lua;
  lua.open_libraries(sol::lib::base);
  auto handler = octarine::dev::MakeEngineCommandHandler(registry, lua, nullptr);

  for (const char* query : {"hash:inf", "hash:-inf", "hash:nan", "hash:1e30"}) {
    std::uint32_t replyOp = 0;
    std::string replyBody;
    const std::vector<char> body(query, query + std::strlen(query));
    handler(octarine::dev::OpCode::Inspect, body, replyOp, replyBody);
    Check(!replyBody.empty() && replyBody[0] == '\1',
          std::string("DevListenDispatch Inspect handles ") + query + " safely without UB");
  }
}
#endif

}  // namespace

OCTARINE_TEST_SUITE(SubsystemsFuzzRegressionTest) {
  TestSceneAssetScannerCyclicHierarchy();
  TestEventBusReentrantUnsubscribeAndDestroy();
#ifndef OCTARINE_SHIPPED
  TestDevListenDispatchSandboxEscape();
  TestDevListenDispatchInspectNonFiniteScaleNoUb();
#endif
  TestInputRecorderOutOfRangeEnumValidation();
  TestAssetCatalogWriteManifestExtremeFloats();
  TestAssetCatalogManifestNonStringKey();
  TestShaderReflectionHugeFloatFieldNoUb();
  return octarine::test::Result();
}
