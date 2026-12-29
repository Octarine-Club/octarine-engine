#include <fuzzer/FuzzedDataProvider.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <sol/sol.hpp>
#include <string>
#include <string_view>
#include <vector>

#include "AssetManager/AssetManager.h"
#include "Components/CameraComponents.h"
#include "Components/NameComponent.h"
#include "Components/PositionComponent.h"
#include "Components/RotationComponent.h"
#include "Components/ScaleComponent.h"
#include "Components/SpriteComponent.h"
#include "Components/TextLabelComponent.h"
#include "Components/ViewportInfo.h"
#include "ECS/Registry.h"
#include "EventBus/EventBus.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "General/AngleUnit.h"
#include "General/Color.h"
#include "General/Logger.h"
#include "General/LuaEscape.h"
#include "General/ThreadPool.h"
#include "Lua/Bindings/InputSystemLuaBinding.h"
#include "Lua/Bindings/LuaComponentRegistry.h"
#include "Lua/Bindings/RegisterAllBindings.h"
#include "Lua/LuaApiManifest.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/LuaEntityLoader.h"
#include "Lua/LuaTableSaveCodec.h"
#include "Lua/LuaTableSerializer.h"
#include "Lua/Modules/RegisterAllModules.h"
#include "Lua/Particles/ParticlePresetLoader.h"
#include "Renderer/MaterialPlan.h"
#include "Renderer/MaterialRegistry.h"
#include "Renderer/RenderQueue.h"
#include "Renderer/SpriteRenderCache.h"
#include "Systems/InputSystem.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/ScriptSystem.h"
#include "Systems/TilemapSystem.h"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

namespace {

constexpr std::size_t kMaxInputBytes = 16384;
constexpr int kFuzzInstructionLimit = 50000;
constexpr std::size_t kFuzzLuaAllocLimitBytes = 16ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaxAdversarialDepth = 10;

void FuzzInstructionHook(lua_State* L, lua_Debug* /*ar*/) { luaL_error(L, "fuzz instruction limit exceeded"); }

struct ScopedInstructionHook {
  explicit ScopedInstructionHook(lua_State* L, int count = kFuzzInstructionLimit) noexcept
      : L_(L), oldHook_(lua_gethook(L)), oldMask_(lua_gethookmask(L)), oldCount_(lua_gethookcount(L)) {
    lua_sethook(L_, &FuzzInstructionHook, LUA_MASKCOUNT, count);
  }
  ~ScopedInstructionHook() { lua_sethook(L_, oldHook_, oldMask_, oldCount_); }

  ScopedInstructionHook(const ScopedInstructionHook&) = delete;
  ScopedInstructionHook& operator=(const ScopedInstructionHook&) = delete;

  lua_State* L_;
  lua_Hook oldHook_;
  int oldMask_;
  int oldCount_;
};

struct FuzzAllocBudget {
  lua_Alloc origFn{nullptr};
  void* origUd{nullptr};
  std::size_t netBytes{0};
  std::size_t maxBytes{kFuzzLuaAllocLimitBytes};
};

void* FuzzBoundedAlloc(void* ud, void* ptr, std::size_t osize, std::size_t nsize) {
  auto* st = static_cast<FuzzAllocBudget*>(ud);
  if (nsize == 0) {
    if (ptr != nullptr && st->netBytes >= osize) {
      st->netBytes -= osize;
    }
    return st->origFn(st->origUd, ptr, osize, 0);
  }
  const std::size_t oldSize = (ptr != nullptr) ? osize : 0;
  if (nsize > oldSize) {
    const std::size_t delta = nsize - oldSize;
    if (delta > st->maxBytes || st->netBytes > st->maxBytes - delta) {
      return nullptr;
    }
  }
  void* res = st->origFn(st->origUd, ptr, osize, nsize);
  if (res != nullptr) {
    if (nsize >= oldSize) {
      st->netBytes += (nsize - oldSize);
    } else if (st->netBytes >= (oldSize - nsize)) {
      st->netBytes -= (oldSize - nsize);
    }
  }
  return res;
}

struct ScopedAllocBudget {
  ScopedAllocBudget(lua_State* L, std::size_t maxBytes) noexcept : L_(L) {
    budget_.origFn = lua_getallocf(L_, &budget_.origUd);
    budget_.maxBytes = maxBytes;
    if (budget_.origFn != nullptr) {
      lua_setallocf(L_, &FuzzBoundedAlloc, &budget_);
    }
  }
  ~ScopedAllocBudget() {
    if (budget_.origFn != nullptr) {
      lua_setallocf(L_, budget_.origFn, budget_.origUd);
    }
  }

  ScopedAllocBudget(const ScopedAllocBudget&) = delete;
  ScopedAllocBudget& operator=(const ScopedAllocBudget&) = delete;

  lua_State* L_;
  FuzzAllocBudget budget_{};
};

const std::string& GetFuzzSandboxSaveDir() {
  static const std::string kDir = []() {
    const auto p = std::filesystem::temp_directory_path() /
                   ("octarine_fuzz_lua_save_" + std::to_string(static_cast<long long>(getpid())));
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
    std::filesystem::create_directories(p, ec);
    std::atexit([]() {
      const auto dir = std::filesystem::temp_directory_path() /
                       ("octarine_fuzz_lua_save_" + std::to_string(static_cast<long long>(getpid())));
      std::error_code cleanupEc;
      std::filesystem::remove_all(dir, cleanupEc);
    });
    return p.string();
  }();
  return kDir;
}

void CleanFuzzSandboxSaveDir() {
  std::error_code ec;
  const std::filesystem::path dir(GetFuzzSandboxSaveDir());
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    std::filesystem::remove_all(entry.path(), ec);
  }
}

void EnsureOneTimeInit() {
  static const bool kInit = []() {
    Logger::Init();
    Logger::SetLevel("off");
    Logger::SetStdoutLevel("off");
    RegisterAllLuaBindings();
    return true;
  }();
  (void)kInit;
}

class FuzzLuaContext final : public LuaBindingContext {
 public:
  explicit FuzzLuaContext(bool enableSaveDir)
      : registry_(std::make_unique<Registry>()),
        eventBus_(std::make_unique<EventBus>()),
        saveDir_(enableSaveDir ? GetFuzzSandboxSaveDir() : std::string{}) {
    GameConfig cfg{};
    cfg.GetEngineOptions().headless = true;
    cfg.windowWidth = 1280;
    cfg.windowHeight = 720;
    registry_->Set<GameConfig>(std::move(cfg));

    CameraComponent cam{};
    cam.viewport = {0.0F, 0.0F, 1280.0F, 720.0F};
    registry_->Set<CameraComponent>(cam);

    registry_->Set<ViewportInfo>(ViewportInfo{});
    registry_->Set<RenderQueue>(RenderQueue(32));
    registry_->Set<SpriteRenderCache>(SpriteRenderCache{});
    auto& assets = registry_->Set<AssetManager>(AssetManager{});
    auto& materials = registry_->Set<MaterialRegistry>(MaterialRegistry(nullptr, &assets));
    registry_->Set<octarine::particles::ParticleWorld>(octarine::particles::ParticleWorld(2U, 1U));

    context_.eventBus = eventBus_.get();
    context_.assets = &assets;
    context_.materials = &materials;
    context_.sdlWindow = nullptr;
    context_.sdlRenderer = nullptr;
    context_.mixer = nullptr;
    registry_->Set<EngineContext>(context_);
  }

  [[nodiscard]] Registry* GetRegistry() const override { return registry_.get(); }
  [[nodiscard]] SDL_Renderer* GetRenderer() const override { return nullptr; }
  [[nodiscard]] EngineContext& GetContext() override { return context_; }

  void LoadScene(const std::string& /*scenePath*/) override {}
  void ReloadScene() override {}
  void StopScene() override {}
  void TrackSceneAssets(const std::vector<std::string>& /*assetIds*/) override {}

  [[nodiscard]] bool IsBakeMode() const override { return false; }
  void RecordBakeValidationFailures(int /*failures*/) override {}

  [[nodiscard]] std::string GetProjectPath() const override { return {}; }
  std::string GetSaveDataPath() override { return saveDir_; }
  void RequestQuit() override {}

 private:
  std::unique_ptr<Registry> registry_;
  std::unique_ptr<EventBus> eventBus_;
  EngineContext context_{};
  std::string saveDir_;
};

// Member order guarantees inputSystem and ctx destruct BEFORE lua closes.
struct FuzzLuaEnv {
  sol::state lua;
  FuzzLuaContext ctx;
  InputSystem inputSystem;
  Entity liveEntityA{};
  Entity liveEntityB{};
  Entity deadEntity{};

  explicit FuzzLuaEnv(bool enableSaveDir = false) : ctx(enableSaveDir) {
    lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::string, sol::lib::table);
    lua["dofile"] = sol::lua_nil;
    lua["loadfile"] = sol::lua_nil;

    ScriptSystem scriptSystem;
    scriptSystem.CreateLuaBindings(lua);
    RegisterAllLuaModules(lua, ctx);
    LuaSystemBinding<InputSystem>::bind(lua, inputSystem);

    // Neutralize host-OS side-effecting functions so fuzzed snippets cannot toggle headless mode off
    // or generate zip archives on disk. Because headless stays true, open_external_url and
    // set_clipboard_text remain callable and safely exercise their validation paths without OS calls.
    lua["set_headless"] = [](bool) {};
    lua["export_diagnostic_bundle"] = [](sol::this_state ts) {
      sol::state_view sv(ts);
      sol::table t = sv.create_table();
      t["ok"] = false;
      return t;
    };

    lua["game_window_width"] = 1280;
    lua["game_window_height"] = 720;
    lua["oct_startup_mode"] = std::string("");
    lua["oct_dev_mode"] = false;

    Registry* reg = ctx.GetRegistry();
    liveEntityA = reg->CreateEntity();
    reg->AddComponent(liveEntityA, NameComponent("hero"));
    reg->AddComponent(liveEntityA, PositionComponent(glm::vec2(10.0F, 20.0F)));
    reg->AddComponent(liveEntityA, ScaleComponent(1.0F, 1.0F));
    reg->AddComponent(liveEntityA, RotationComponent(0.0F));
    reg->AddComponent(liveEntityA, SpriteComponent("tex", 32.0F, 32.0F, 0, true, 0.0F, 0.0F));
    reg->AddComponent(liveEntityA, TextLabelComponent{});

    liveEntityB = reg->CreateEntity();
    reg->AddComponent(liveEntityB, NameComponent("child"));
    reg->AddComponent(liveEntityB, PositionComponent(glm::vec2(5.0F, -5.0F)));
    reg->SetParent(liveEntityB, liveEntityA);

    deadEntity = reg->CreateEntity();
    reg->AddComponent(deadEntity, PositionComponent(glm::vec2(1.0F, 2.0F)));
    reg->BlamEntity(deadEntity);
    reg->Update(0.016F);

    lua["e1"] = liveEntityA;
    lua["e2"] = liveEntityB;
    lua["e_dead"] = deadEntity;
    lua["v1"] = glm::vec2(3.0F, 4.0F);
    lua["c1"] = octarine::Color{255, 128, 64, 255};
  }
};

sol::object MakeAdversarialValue(sol::state_view lua, FuzzedDataProvider& fdp, const FuzzLuaEnv* env,
                                 std::size_t depth) {
  const uint8_t kind = fdp.ConsumeIntegralInRange<uint8_t>(0, depth >= kMaxAdversarialDepth ? 13 : 17);
  switch (kind) {
    case 0:
      return sol::lua_nil;
    case 1:
      return sol::make_object(lua, fdp.ConsumeBool());
    case 2:
      return sol::make_object(lua, fdp.ConsumeIntegralInRange<int64_t>(-1000, 1000));
    case 3: {
      static constexpr std::array<int64_t, 6> kEdgeInts = {0,
                                                           -1,
                                                           1,
                                                           std::numeric_limits<int32_t>::max(),
                                                           std::numeric_limits<int32_t>::min(),
                                                           std::numeric_limits<int64_t>::max()};
      return sol::make_object(lua, kEdgeInts[fdp.ConsumeIntegralInRange<std::size_t>(0, kEdgeInts.size() - 1)]);
    }
    case 4:
      return sol::make_object(lua, std::numeric_limits<double>::quiet_NaN());
    case 5:
      return sol::make_object(
          lua, fdp.ConsumeBool() ? std::numeric_limits<double>::infinity() : -std::numeric_limits<double>::infinity());
    case 6:
      return sol::make_object(lua, -0.0);
    case 7:
      return sol::make_object(lua, fdp.ConsumeFloatingPoint<double>());
    case 8: {
      const std::string s = fdp.ConsumeRandomLengthString(64);
      return sol::make_object(lua, s);
    }
    case 9: {
      std::string withNull = fdp.ConsumeRandomLengthString(16);
      withNull.push_back('\0');
      withNull += fdp.ConsumeRandomLengthString(16);
      return sol::make_object(lua, withNull);
    }
    case 10: {
      static constexpr std::array<const char*, 12> kStrings = {"",     "../escape", "/etc/passwd", "blend",
                                                               "add",  "point",     "circle",      "linear",
                                                               "step", "fill",      "center",      "toroidal"};
      return sol::make_object(lua,
                              std::string(kStrings[fdp.ConsumeIntegralInRange<std::size_t>(0, kStrings.size() - 1)]));
    }
    case 11:
      return sol::make_object(lua, glm::vec2(fdp.ConsumeFloatingPoint<float>(), fdp.ConsumeFloatingPoint<float>()));
    case 12:
      if (env != nullptr) {
        const uint8_t which = fdp.ConsumeIntegralInRange<uint8_t>(0, 3);
        if (which == 0) return sol::make_object(lua, env->liveEntityA);
        if (which == 1) return sol::make_object(lua, env->liveEntityB);
        if (which == 2) return sol::make_object(lua, env->deadEntity);
      }
      return sol::make_object(lua, Entity{fdp.ConsumeIntegral<EntityID>()});
    case 13:
      return sol::make_object(lua, sol::protected_function(lua.load("return 1")));
    case 14: {
      // Nested mixed table.
      sol::table tbl = lua.create_table();
      const uint8_t count = fdp.ConsumeIntegralInRange<uint8_t>(0, 6);
      for (uint8_t i = 0; i < count && fdp.remaining_bytes() > 0; ++i) {
        const uint8_t keyKind = fdp.ConsumeIntegralInRange<uint8_t>(0, 3);
        sol::object val = MakeAdversarialValue(lua, fdp, env, depth + 1);
        if (keyKind == 0) {
          tbl[static_cast<int>(i + 1)] = val;
        } else if (keyKind == 1) {
          tbl[fdp.ConsumeRandomLengthString(16)] = val;
        } else if (keyKind == 2) {
          static constexpr std::array<const char*, 18> kCommonKeys = {
              "x",     "y",          "r",        "g",    "b",   "a",    "width", "height", "radius",
              "value", "components", "entities", "name", "tag", "tags", "type",  "min",    "max"};
          tbl[kCommonKeys[fdp.ConsumeIntegralInRange<std::size_t>(0, kCommonKeys.size() - 1)]] = val;
        } else {
          tbl[fdp.ConsumeBool()] = val;
        }
      }
      return tbl;
    }
    case 15: {
      // Cyclic table.
      sol::table tbl = lua.create_table();
      tbl["self"] = tbl;
      tbl[1] = tbl;
      return tbl;
    }
    case 16:
      return sol::make_object(lua, octarine::Color{fdp.ConsumeIntegral<uint8_t>(), fdp.ConsumeIntegral<uint8_t>(),
                                                   fdp.ConsumeIntegral<uint8_t>(), fdp.ConsumeIntegral<uint8_t>()});
    default: {
      // Deeply nested table chain (up to 72 levels).
      sol::table root = lua.create_table();
      sol::table cur = root;
      const int chainLen = fdp.ConsumeIntegralInRange<int>(2, 72);
      for (int i = 0; i < chainLen; ++i) {
        sol::table next = lua.create_table();
        cur["n"] = next;
        cur = next;
      }
      return root;
    }
  }
}

void InvokeProtected(sol::state_view lua, const sol::object& fnObj, const std::vector<sol::object>& args) {
  if (!fnObj.valid() || fnObj.get_type() != sol::type::function) {
    return;
  }
  sol::protected_function fn = fnObj.as<sol::protected_function>();
  ScopedInstructionHook hook(lua.lua_state());
  ScopedAllocBudget allocGuard(lua.lua_state(), kFuzzLuaAllocLimitBytes);
  sol::protected_function_result res;
  switch (args.size()) {
    case 0:
      res = fn();
      break;
    case 1:
      res = fn(args[0]);
      break;
    case 2:
      res = fn(args[0], args[1]);
      break;
    case 3:
      res = fn(args[0], args[1], args[2]);
      break;
    case 4:
      res = fn(args[0], args[1], args[2], args[3]);
      break;
    case 5:
      res = fn(args[0], args[1], args[2], args[3], args[4]);
      break;
    default:
      res = fn(args[0], args[1], args[2], args[3], args[4], args[5]);
      break;
  }
  (void)res;
}

// Mode 0: LuaEscape + LuaTableSerializer + LuaTableSaveCodec
void FuzzSerializerAndCodec(FuzzedDataProvider& fdp) {
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::string, sol::lib::table);

  const uint8_t action = fdp.ConsumeIntegralInRange<uint8_t>(0, 3);
  if (action == 0) {
    const std::string raw = fdp.ConsumeRemainingBytesAsString();
    const std::string escaped = EscapeLua(raw);
    (void)escaped;

    lua_table_serializer::DeserializeLimits limits;
    limits.maxDepth = 32;
    limits.maxNodes = 4096;
    limits.maxBytes = kMaxInputBytes;
    sol::table outTbl;
    std::string err;
    if (lua_table_serializer::Deserialize(lua, raw, outTbl, &err, limits)) {
      std::string reserialized;
      std::string serErr;
      if (lua_table_serializer::Serialize(outTbl, reserialized, &serErr)) {
        sol::table roundTrip;
        std::string rtErr;
        (void)lua_table_serializer::Deserialize(lua, reserialized, roundTrip, &rtErr, limits);
      }
    }
  } else if (action == 1) {
    const bool allowFallback = fdp.ConsumeBool();
    const int maxDepth = fdp.ConsumeIntegralInRange<int>(0, 80);
    const std::size_t maxNodes = fdp.ConsumeIntegralInRange<std::size_t>(0, 2048);
    const std::size_t maxBytes = fdp.ConsumeIntegralInRange<std::size_t>(0, kMaxInputBytes);
    const std::string raw = fdp.ConsumeRemainingBytesAsString();

    octarine::LuaTableSaveCodecOptions opts;
    opts.allowSandboxFallback = allowFallback;
    opts.limits.maxDepth = maxDepth;
    opts.limits.maxNodes = maxNodes;
    opts.limits.maxBytes = maxBytes;
    opts.fallbackInstructionLimit = 20000;
    opts.fallbackAllocLimitBytes = 512ULL * 1024ULL;

    octarine::LuaTableSaveCodec codec(lua, std::move(opts));
    sol::table outTbl;
    octarine::SaveErrorCode code = octarine::SaveErrorCode::Ok;
    std::string err;
    if (codec.DecodeWithCode(raw, outTbl, code, err)) {
      std::string encoded;
      std::string encErr;
      (void)codec.Encode(outTbl, encoded, &encErr);
    }
  } else {
    // Build adversarial table (cyclic, deep, NaN/Inf, mixed keys, userdata, functions) and serialize/encode.
    sol::object obj = MakeAdversarialValue(lua, fdp, nullptr, 0);
    sol::table tbl = obj.is<sol::table>() ? obj.as<sol::table>() : lua.create_table();
    if (!obj.is<sol::table>()) {
      tbl["v"] = obj;
      tbl[1] = MakeAdversarialValue(lua, fdp, nullptr, 1);
    }
    std::string out;
    std::string err;
    (void)lua_table_serializer::Serialize(tbl, out, &err);

    octarine::LuaTableSaveCodec codec(lua);
    std::string encoded;
    std::string encErr;
    if (codec.Encode(tbl, encoded, &encErr)) {
      sol::table decoded;
      std::string decErr;
      (void)codec.Decode(encoded, 1U, decoded, &decErr);
    }
  }
}

// Mode 1: ParticlePresetLoader (LoadPresetsFromBuffer + DefineEffectFromLuaTable + SerializeEffectToLua)
void FuzzParticlePresetLoader(FuzzedDataProvider& fdp) {
  octarine::particles::ParticleWorld world(2U, 1U);
  const uint8_t action = fdp.ConsumeIntegralInRange<uint8_t>(0, 2);
  if (action == 0) {
    const std::string sourceName = fdp.ConsumeRandomLengthString(32);
    const std::string sourcePath = fdp.ConsumeRandomLengthString(48);
    const bool sceneScoped = fdp.ConsumeBool();
    const std::string text = fdp.ConsumeRemainingBytesAsString();
    const auto res = octarine::particles::LoadPresetsFromBuffer(world, sourceName, text, sourcePath, sceneScoped);
    if (res.ok && !res.effectIds.empty()) {
      const std::string serialized = octarine::particles::SerializeEffectsToLua(world.Effects(), res.effectIds);
      (void)octarine::particles::LoadPresetsFromBuffer(world, "roundtrip.particles.lua", serialized);
    }
  } else {
    sol::state lua;
    lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::table);
    sol::table defTbl = lua.create_table();
    static constexpr std::array<const char*, 36> kPresetKeys = {
        "name",           "version",     "max_particles", "emission_rate", "rate",          "burst",
        "burst_count",    "duration",    "looping",       "lifetime",      "speed",         "size",
        "angle",          "angle_rad",   "ang_vel",       "drag",          "gravity",       "color",
        "color_gradient", "size_curve",  "rot_curve",     "speed_curve",   "blend_mode",    "render_mode",
        "shape",          "height_2_5d", "reduced_flash", "flipbook",      "flipbook_cols", "flipbook_rows",
        "flipbook_fps",   "layers",      "clock",         "layer",         "texture",       "vertex_color_mode"};
    const uint8_t fieldCount = fdp.ConsumeIntegralInRange<uint8_t>(0, 12);
    for (uint8_t i = 0; i < fieldCount && fdp.remaining_bytes() > 0; ++i) {
      const char* k = kPresetKeys[fdp.ConsumeIntegralInRange<std::size_t>(0, kPresetKeys.size() - 1)];
      defTbl[k] = MakeAdversarialValue(lua, fdp, nullptr, 1);
    }
    const std::string effectName = fdp.ConsumeRandomLengthString(24);
    std::string err;
    const auto id = octarine::particles::DefineEffectFromLuaTable(world, effectName, defTbl, fdp.ConsumeBool(), &err);
    if (id.IsValid()) {
      const std::string luaOut = octarine::particles::SerializeEffectToLua(world.Effects(), id);
      (void)luaOut;
    }
  }
}

// Mode 2: LuaEntityLoader + Component Registry accessors + Borrow guard + Component usertypes
void FuzzEntityLoaderAndComponents(FuzzedDataProvider& fdp) {
  FuzzLuaEnv env(false);
  sol::state& lua = env.lua;
  const auto& comps = LuaComponentRegistry::all();
  if (comps.empty()) {
    return;
  }

  const uint8_t action = fdp.ConsumeIntegralInRange<uint8_t>(0, 2);
  if (action == 0) {
    // Adversarial load_entity table through Lua protected call.
    sol::table root = lua.create_table();
    if (fdp.ConsumeBool()) root["name"] = MakeAdversarialValue(lua, fdp, &env, 1);
    if (fdp.ConsumeBool()) root["tag"] = MakeAdversarialValue(lua, fdp, &env, 1);
    if (fdp.ConsumeBool()) root["tags"] = MakeAdversarialValue(lua, fdp, &env, 1);
    if (fdp.ConsumeBool()) root["entity_mask"] = MakeAdversarialValue(lua, fdp, &env, 1);

    sol::table compTbl = lua.create_table();
    const uint8_t numComps = fdp.ConsumeIntegralInRange<uint8_t>(0, 6);
    for (uint8_t i = 0; i < numComps && fdp.remaining_bytes() > 0; ++i) {
      const uint8_t kind = fdp.ConsumeIntegralInRange<uint8_t>(0, 3);
      if (kind == 0) {
        compTbl["transform"] = MakeAdversarialValue(lua, fdp, &env, 1);
      } else if (kind == 1) {
        const auto& entry = comps[fdp.ConsumeIntegralInRange<std::size_t>(0, comps.size() - 1)];
        compTbl[entry.luaKey] = MakeAdversarialValue(lua, fdp, &env, 1);
      } else if (kind == 2) {
        // Array-wrapped inner component table.
        sol::table inner = lua.create_table();
        const auto& entry = comps[fdp.ConsumeIntegralInRange<std::size_t>(0, comps.size() - 1)];
        inner[entry.luaKey] = MakeAdversarialValue(lua, fdp, &env, 2);
        compTbl[static_cast<int>(i + 1)] = inner;
      } else {
        compTbl[fdp.ConsumeRandomLengthString(16)] = MakeAdversarialValue(lua, fdp, &env, 1);
      }
    }
    root["components"] = compTbl;

    if (fdp.ConsumeBool()) {
      const uint8_t entKind = fdp.ConsumeIntegralInRange<uint8_t>(0, 3);
      if (entKind == 0) {
        // Cyclic entities tree.
        sol::table children = lua.create_table();
        children[1] = root;
        root["entities"] = children;
      } else if (entKind == 1) {
        // Child table with mixed valid and invalid entries.
        sol::table children = lua.create_table();
        sol::table child = lua.create_table();
        child["name"] = "child_ent";
        children[1] = child;
        children[2] = MakeAdversarialValue(lua, fdp, &env, 2);
        root["entities"] = children;
      } else {
        root["entities"] = MakeAdversarialValue(lua, fdp, &env, 1);
      }
    }

    InvokeProtected(lua, lua["load_entity"], {root});
  } else if (action == 1) {
    // Component registry accessors: add / has / get / try_get / remove with live, dead, invalid, wrong-type args.
    sol::table regTbl = lua["registry"];
    const uint8_t ops = fdp.ConsumeIntegralInRange<uint8_t>(1, 8);
    for (uint8_t i = 0; i < ops && fdp.remaining_bytes() > 0; ++i) {
      const auto& entry = comps[fdp.ConsumeIntegralInRange<std::size_t>(0, comps.size() - 1)];
      const uint8_t op = fdp.ConsumeIntegralInRange<uint8_t>(0, 4);
      const sol::object entArg = MakeAdversarialValue(lua, fdp, &env, 1);
      if (op == 0) {
        const sol::object dataArg = MakeAdversarialValue(lua, fdp, &env, 1);
        InvokeProtected(lua, regTbl["add_" + entry.luaKey], {entArg, dataArg});
      } else if (op == 1) {
        InvokeProtected(lua, regTbl["has_" + entry.luaKey], {entArg});
      } else if (op == 2) {
        InvokeProtected(lua, regTbl["get_" + entry.luaKey], {entArg});
      } else if (op == 3) {
        InvokeProtected(lua, regTbl["try_get_" + entry.luaKey], {entArg});
      } else {
        InvokeProtected(lua, regTbl["remove_" + entry.luaKey], {entArg});
      }
    }
  } else {
    // Stale borrowed userdata + component property reads/writes after structural relocation or destruction.
    const auto& entry = comps[fdp.ConsumeIntegralInRange<std::size_t>(0, comps.size() - 1)];
    lua["fuzz_key"] = entry.luaKey;
    lua["fuzz_field"] = fdp.ConsumeRandomLengthString(16);
    lua["fuzz_val"] = MakeAdversarialValue(lua, fdp, &env, 2);
    const bool mutateBeforeRead = fdp.ConsumeBool();
    const bool destroyEntity = fdp.ConsumeBool();
    lua["fuzz_mutate"] = mutateBeforeRead;
    lua["fuzz_destroy"] = destroyEntity;

    ScopedInstructionHook hook(lua.lua_state());
    ScopedAllocBudget allocGuard(lua.lua_state(), kFuzzLuaAllocLimitBytes);
    (void)lua.safe_script(R"LUA(
      local add_fn = registry["add_" .. fuzz_key]
      local get_fn = registry["try_get_" .. fuzz_key]
      local rem_fn = registry["remove_" .. fuzz_key]
      local c = add_fn(e1, {})
      if fuzz_mutate then
        rem_fn(e1)
      end
      if fuzz_destroy then
        blam(e1)
      end
      if c ~= nil then
        local _ = c[fuzz_field]
        c[fuzz_field] = fuzz_val
      end
      local _ = get_fn(e_dead)
    )LUA",
                          sol::script_pass_on_error);
    if (destroyEntity) {
      env.ctx.GetRegistry()->Update(0.016F);
      (void)lua.safe_script(R"LUA(
        local get_fn = registry["try_get_" .. fuzz_key]
        local c = get_fn(e1)
      )LUA",
                            sol::script_pass_on_error);
    }
  }
}

// Mode 3: Structured Module API Fuzzer (calls bound module functions directly with adversarial args)
void FuzzStructuredModuleApis(FuzzedDataProvider& fdp) {
  const bool useStorage = fdp.ConsumeBool();
  FuzzLuaEnv env(useStorage);
  sol::state& lua = env.lua;

  static constexpr std::array<const char*, 70> kGlobalFuncs = {
      "log",
      "log_e",
      "log_w",
      "log_i",
      "print",
      "log_table",
      "read_file_lines",
      "import",
      "clear_import_cache",
      "get_asset_path",
      "has_catalog_asset",
      "rescan_asset_catalog",
      "play_sound",
      "set_audio_cue_gain",
      "set_native_sfx_volume",
      "set_audio_clip_limits",
      "blam",
      "get_name",
      "set_name",
      "find_entity_by_name",
      "has_tag",
      "add_tag",
      "remove_tag",
      "get_position",
      "get_position_xy",
      "set_position",
      "set_rotation",
      "set_sprite_src_rect",
      "set_text_label_font",
      "get_text_label_font",
      "set_sprite_world_size",
      "get_sprite_src_rect",
      "set_sprite_region",
      "set_sprite_material",
      "get_sprite_material",
      "set_primitive_material",
      "get_primitive_material",
      "set_text_material",
      "get_text_material",
      "get_entity_children",
      "are_colliding",
      "set_ui_nine_slice",
      "load_asset",
      "acquire_scene_assets",
      "load_entity",
      "set_sim_substeps",
      "set_fixed_dt",
      "set_time_scale",
      "set_max_frame_dt",
      "set_sim_seed",
      "set_deterministic",
      "set_fps_target",
      "get_state_hash",
      "get_env",
      "set_game_map_dimensions",
      "set_camera_zoom",
      "set_layer_y_sort",
      "set_window_mode",
      "set_fullscreen",
      "set_fullscreen_resolution",
      "set_presentation_mode",
      "set_texture_scale_mode",
      "set_vsync",
      "set_window_size",
      "set_window_position",
      "set_master_volume",
      "set_audio_muted",
      "open_external_url",
      "set_clipboard_text",
      "set_hot_reload_enabled",
  };

  static constexpr std::array<const char*, 13> kTableNamespaces = {
      "registry", "audio",  "ui",  "storage", "tilemap",  "materials", "particles",
      "camera",   "replay", "dev", "input",   "settings", "hot_reload"};

  const uint8_t callCount = fdp.ConsumeIntegralInRange<uint8_t>(1, 6);
  for (uint8_t c = 0; c < callCount && fdp.remaining_bytes() > 0; ++c) {
    sol::object fnObj = sol::lua_nil;
    if (fdp.ConsumeBool()) {
      const char* name = kGlobalFuncs[fdp.ConsumeIntegralInRange<std::size_t>(0, kGlobalFuncs.size() - 1)];
      fnObj = lua[name];
    } else {
      const char* ns = kTableNamespaces[fdp.ConsumeIntegralInRange<std::size_t>(0, kTableNamespaces.size() - 1)];
      const sol::object tblObj = lua[ns];
      if (tblObj.is<sol::table>()) {
        const sol::table tbl = tblObj.as<sol::table>();
        std::vector<std::pair<std::string, sol::object>> fns;
        for (const auto& [k, v] : tbl) {
          if (v.get_type() == sol::type::function && k.is<std::string>()) {
            const std::string key = k.as<std::string>();
            // Skip dev.preview_particle here because frames=36000 is slow; exercised separately with bounded opts.
            if (std::string_view(ns) == "dev" && key == "preview_particle") {
              continue;
            }
            fns.emplace_back(key, v);
          }
        }
        std::sort(fns.begin(), fns.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        if (!fns.empty()) {
          fnObj = fns[fdp.ConsumeIntegralInRange<std::size_t>(0, fns.size() - 1)].second;
        }
      }
    }

    const uint8_t argCount = fdp.ConsumeIntegralInRange<uint8_t>(0, 6);
    std::vector<sol::object> args;
    args.reserve(argCount);
    for (uint8_t a = 0; a < argCount && fdp.remaining_bytes() > 0; ++a) {
      args.push_back(MakeAdversarialValue(lua, fdp, &env, 1));
    }
    InvokeProtected(lua, fnObj, args);
  }

  if (useStorage) {
    CleanFuzzSandboxSaveDir();
  }
}

// Mode 6: Type-aware structured calls for Entity, UI, Storage, Tilemap, Particles, Materials, Audio, Input, Dev
void FuzzTypedSubsystemChains(FuzzedDataProvider& fdp) {
  const uint8_t domain = fdp.ConsumeIntegralInRange<uint8_t>(0, 6);
  const bool needSaveDir = (domain == 2);
  FuzzLuaEnv env(needSaveDir);
  sol::state& lua = env.lua;

  auto pickEntity = [&]() -> sol::object {
    const uint8_t which = fdp.ConsumeIntegralInRange<uint8_t>(0, 3);
    if (which == 0) return sol::make_object(lua, env.liveEntityA);
    if (which == 1) return sol::make_object(lua, env.liveEntityB);
    if (which == 2) return sol::make_object(lua, env.deadEntity);
    return sol::make_object(lua, Entity{fdp.ConsumeIntegral<EntityID>()});
  };

  if (domain == 0) {
    // Entity + UI + component usertype fields/methods with real Entity handles + adversarial args.
    static constexpr std::array<const char*, 24> kEntityFns = {"get_name",
                                                               "set_name",
                                                               "find_entity_by_name",
                                                               "has_tag",
                                                               "add_tag",
                                                               "remove_tag",
                                                               "get_position",
                                                               "get_position_xy",
                                                               "set_position",
                                                               "set_rotation",
                                                               "set_sprite_src_rect",
                                                               "set_text_label_font",
                                                               "get_text_label_font",
                                                               "set_sprite_world_size",
                                                               "get_sprite_src_rect",
                                                               "set_sprite_region",
                                                               "set_sprite_material",
                                                               "get_sprite_material",
                                                               "set_primitive_material",
                                                               "get_primitive_material",
                                                               "set_text_material",
                                                               "get_text_material",
                                                               "get_entity_children",
                                                               "set_ui_nine_slice"};
    const uint8_t calls = fdp.ConsumeIntegralInRange<uint8_t>(1, 8);
    for (uint8_t i = 0; i < calls && fdp.remaining_bytes() > 0; ++i) {
      if (fdp.ConsumeBool()) {
        const char* fnName = kEntityFns[fdp.ConsumeIntegralInRange<std::size_t>(0, kEntityFns.size() - 1)];
        std::vector<sol::object> args;
        args.push_back(pickEntity());
        const uint8_t extra = fdp.ConsumeIntegralInRange<uint8_t>(0, 5);
        for (uint8_t a = 0; a < extra && fdp.remaining_bytes() > 0; ++a) {
          args.push_back(MakeAdversarialValue(lua, fdp, &env, 1));
        }
        InvokeProtected(lua, lua[fnName], args);
      } else {
        sol::table uiTbl = lua["ui"];
        static constexpr std::array<const char*, 12> kUiFns = {"anchor", "flex",        "canvas",     "z_index",
                                                               "box",    "clip",        "nine_slice", "scroll",
                                                               "focus",  "get_focused", "set_scale",  "set_scale_mode"};
        const char* fnName = kUiFns[fdp.ConsumeIntegralInRange<std::size_t>(0, kUiFns.size() - 1)];
        std::vector<sol::object> args;
        if (std::string_view(fnName) != "get_focused" && std::string_view(fnName) != "set_scale" &&
            std::string_view(fnName) != "set_scale_mode") {
          args.push_back(pickEntity());
        }
        const uint8_t extra = fdp.ConsumeIntegralInRange<uint8_t>(0, 3);
        for (uint8_t a = 0; a < extra && fdp.remaining_bytes() > 0; ++a) {
          args.push_back(MakeAdversarialValue(lua, fdp, &env, 1));
        }
        InvokeProtected(lua, uiTbl[fnName], args);
      }
    }
    // Hierarchy parent/child cycle and blam paths.
    sol::table regTbl = lua["registry"];
    InvokeProtected(lua, regTbl["set_parent"], {pickEntity(), pickEntity()});
    InvokeProtected(lua, regTbl["get_parent"], {pickEntity()});
    InvokeProtected(lua, lua["are_colliding"], {pickEntity(), pickEntity()});
    InvokeProtected(lua, lua["blam"], {MakeAdversarialValue(lua, fdp, &env, 1)});
  } else if (domain == 1) {
    // Tilemap load_data / load_json / queries / overrides with adversarial props & fields.
    sol::table tmTbl = lua["tilemap"];
    if (fdp.ConsumeBool()) {
      sol::table dataTbl = lua.create_table();
      dataTbl["tile_size"] = MakeAdversarialValue(lua, fdp, &env, 2);
      dataTbl["chunk_grid_width"] = fdp.ConsumeIntegralInRange<int>(-4, 16);
      dataTbl["chunk_grid_height"] = fdp.ConsumeIntegralInRange<int>(-4, 16);

      sol::table tsList = lua.create_table();
      sol::table ts = lua.create_table();
      ts["id"] = fdp.ConsumeRandomLengthString(12);
      ts["width"] = MakeAdversarialValue(lua, fdp, &env, 2);
      ts["height"] = MakeAdversarialValue(lua, fdp, &env, 2);
      ts["tile_size"] = fdp.ConsumeIntegralInRange<int>(-2, 32);
      tsList[1] = ts;
      dataTbl["tilesets"] = tsList;

      sol::table tmpls = lua.create_table();
      sol::table tmpl = lua.create_table();
      tmpl["id"] = fdp.ConsumeBool() ? std::string("c0") : fdp.ConsumeRandomLengthString(12);
      tmpl["weight"] = MakeAdversarialValue(lua, fdp, &env, 2);
      tmpl["is_border"] = fdp.ConsumeBool();
      sol::table fields = lua.create_table();
      fields["f_num"] = MakeAdversarialValue(lua, fdp, &env, 2);
      fields["f_str"] = MakeAdversarialValue(lua, fdp, &env, 2);
      tmpl["fields"] = fields;

      sol::table colls = lua.create_table();
      const uint8_t nColls = fdp.ConsumeIntegralInRange<uint8_t>(0, 16);
      for (uint8_t i = 1; i <= nColls; ++i) {
        colls[i] = fdp.ConsumeIntegralInRange<int>(-5, 300);
      }
      tmpl["collisions"] = colls;

      sol::table props = lua.create_table();
      sol::table prop = lua.create_table();
      prop["id"] = "p0";
      prop["x"] = MakeAdversarialValue(lua, fdp, &env, 2);
      prop["y"] = MakeAdversarialValue(lua, fdp, &env, 2);
      prop["fields"] = fields;
      props[1] = prop;
      tmpl["props"] = props;

      sol::table layers = lua.create_table();
      sol::table layer = lua.create_table();
      layer["name"] = "Ground";
      sol::table tiles = lua.create_table();
      sol::table tile = lua.create_table();
      tile["gx"] = fdp.ConsumeIntegralInRange<int>(-4, 8);
      tile["gy"] = fdp.ConsumeIntegralInRange<int>(-4, 8);
      tiles[1] = tile;
      layer["tiles"] = tiles;
      layers[1] = layer;
      tmpl["static_layers"] = layers;
      tmpl["ysort_tiles"] = tiles;

      tmpls[1] = tmpl;
      dataTbl["templates"] = tmpls;

      sol::table opts = lua.create_table();
      opts["stitch_mode"] = fdp.ConsumeBool() ? "procedural_hash" : "toroidal";
      opts["seed"] = fdp.ConsumeIntegral<uint32_t>();
      opts["tile_scale"] = MakeAdversarialValue(lua, fdp, &env, 2);
      InvokeProtected(lua, tmTbl["load_data"], {dataTbl, opts});
    } else {
      const std::string jsonText = fdp.ConsumeRandomLengthString(512);
      InvokeProtected(lua, tmTbl["load_json"], {sol::make_object(lua, jsonText)});
    }
    InvokeProtected(lua, tmTbl["get_templates"], {});
    InvokeProtected(lua, tmTbl["get_tile_at"],
                    {MakeAdversarialValue(lua, fdp, &env, 2), MakeAdversarialValue(lua, fdp, &env, 2)});
    InvokeProtected(lua, tmTbl["raycast"],
                    {MakeAdversarialValue(lua, fdp, &env, 2), MakeAdversarialValue(lua, fdp, &env, 2),
                     MakeAdversarialValue(lua, fdp, &env, 2), MakeAdversarialValue(lua, fdp, &env, 2)});
    InvokeProtected(lua, tmTbl["resolve_circle"],
                    {MakeAdversarialValue(lua, fdp, &env, 2), MakeAdversarialValue(lua, fdp, &env, 2),
                     MakeAdversarialValue(lua, fdp, &env, 2)});
    InvokeProtected(lua, tmTbl["resolve_aabb"],
                    {MakeAdversarialValue(lua, fdp, &env, 2), MakeAdversarialValue(lua, fdp, &env, 2),
                     MakeAdversarialValue(lua, fdp, &env, 2), MakeAdversarialValue(lua, fdp, &env, 2)});
    InvokeProtected(lua, tmTbl["unload"], {});
  } else if (domain == 2) {
    // Storage save envelope + table + corruption + options fuzzing.
    sol::table st = lua["storage"];
    const std::string slot = fdp.ConsumeBool() ? "slot.sav" : fdp.ConsumeRandomLengthString(24);
    sol::table payload = lua.create_table();
    payload["hp"] = MakeAdversarialValue(lua, fdp, &env, 2);
    payload["name"] = fdp.ConsumeRandomLengthString(24);
    sol::table opts = lua.create_table();
    opts["compress"] = fdp.ConsumeBool();
    opts["sign"] = fdp.ConsumeBool();
    opts["backup"] = fdp.ConsumeBool();
    opts["max_backups"] = MakeAdversarialValue(lua, fdp, &env, 2);
    opts["schema_version"] = MakeAdversarialValue(lua, fdp, &env, 2);
    opts["min_schema_version"] = MakeAdversarialValue(lua, fdp, &env, 2);
    opts["max_schema_version"] = MakeAdversarialValue(lua, fdp, &env, 2);
    opts["max_bytes"] = MakeAdversarialValue(lua, fdp, &env, 2);
    opts["quarantine_on_corrupt"] = fdp.ConsumeBool();
    opts["quiet"] = true;
    opts["key"] = fdp.ConsumeRandomLengthString(12);
    if (fdp.ConsumeBool()) {
      opts["meta"] = MakeAdversarialValue(lua, fdp, &env, 2);
    }
    InvokeProtected(lua, st["write_save"], {sol::make_object(lua, slot), payload, opts});
    if (fdp.ConsumeBool()) {
      // Optionally corrupt or overwrite with arbitrary raw bytes.
      InvokeProtected(lua, st["write"],
                      {sol::make_object(lua, slot), sol::make_object(lua, fdp.ConsumeRandomLengthString(256))});
    }
    InvokeProtected(lua, st["peek_save_meta"], {sol::make_object(lua, slot)});
    InvokeProtected(lua, st["read_save"], {sol::make_object(lua, slot), opts});
    InvokeProtected(lua, st["list_saves"], {sol::make_object(lua, ""), opts});
    InvokeProtected(lua, st["copy_save"], {sol::make_object(lua, slot), sol::make_object(lua, "copy.sav")});
    InvokeProtected(lua, st["remove_save"], {sol::make_object(lua, slot)});
    InvokeProtected(lua, st["write_table"], {sol::make_object(lua, "t.lua"), payload});
    InvokeProtected(lua, st["read_table"], {sol::make_object(lua, "t.lua")});
    CleanFuzzSandboxSaveDir();
  } else if (domain == 3) {
    // Particles lifecycle + attractors + bounded dev.preview_particle.
    sol::table pTbl = lua["particles"];
    sol::table def = lua.create_table();
    def["rate"] = MakeAdversarialValue(lua, fdp, &env, 2);
    def["lifetime"] = MakeAdversarialValue(lua, fdp, &env, 2);
    def["speed"] = MakeAdversarialValue(lua, fdp, &env, 2);
    def["size"] = MakeAdversarialValue(lua, fdp, &env, 2);
    def["max_particles"] = fdp.ConsumeIntegralInRange<int>(-10, 64);
    if (fdp.ConsumeBool()) def["color_gradient"] = MakeAdversarialValue(lua, fdp, &env, 1);
    if (fdp.ConsumeBool()) def["size_curve"] = MakeAdversarialValue(lua, fdp, &env, 1);
    if (fdp.ConsumeBool()) def["shape"] = MakeAdversarialValue(lua, fdp, &env, 1);
    if (fdp.ConsumeBool()) def["height_2_5d"] = MakeAdversarialValue(lua, fdp, &env, 1);
    if (fdp.ConsumeBool()) def["flipbook"] = MakeAdversarialValue(lua, fdp, &env, 1);
    if (fdp.ConsumeBool()) def["reduced_flash"] = MakeAdversarialValue(lua, fdp, &env, 1);
    InvokeProtected(lua, pTbl["define"], {sol::make_object(lua, "fx"), def});

    // Also define a known-valid preset so spawn/burst/attractor/preview paths execute deeply.
    ScopedInstructionHook hook(lua.lua_state());
    ScopedAllocBudget allocGuard(lua.lua_state(), kFuzzLuaAllocLimitBytes);
    lua["f_x"] = MakeAdversarialValue(lua, fdp, &env, 2);
    lua["f_y"] = MakeAdversarialValue(lua, fdp, &env, 2);
    lua["f_opt"] = MakeAdversarialValue(lua, fdp, &env, 1);
    lua["f_frames"] = fdp.ConsumeIntegralInRange<int>(0, 3);
    (void)lua.safe_script(R"LUA(
      local id = particles.define("valid_fx", {
        max_particles = 32, rate = 15, lifetime = {0.2, 0.5}, speed = {5, 25}, size = {2, 5},
        color_gradient = { {0, {1, 0.5, 0, 1}}, {1, {0, 0, 1, 0}} },
        size_curve = { {0, 1}, {1, 0.2} },
        shape = { type = "ring", radius = 12, inner_radius = 4 },
        height_2_5d = { enabled = true, z = {0, 4}, vz = {10, 20}, gravity_z = -50 }
      })
      if id then
        local h = particles.spawn(id, f_x, f_y, f_opt)
        particles.burst(id, f_x, f_y, f_opt)
        if h then
          particles.set_position(h, f_x, f_y)
          particles.set_scale(h, f_x)
          particles.set_tint(h, f_opt)
          particles.pause(h)
          particles.resume(h)
          local a = particles.add_attractor(f_opt)
          if a then
            particles.set_attractor(h, a)
            particles.update_attractor(a, f_opt)
            particles.remove_attractor(a)
          end
          particles.stop(h)
        end
        dev.preview_particle(id, { frames = f_frames, dt = 0.016, burst_opts = f_opt })
        particles.get_stats()
        particles.clear()
      end
    )LUA",
                          sol::script_pass_on_error);
  } else if (domain == 4) {
    // Materials + Audio + InputSystem structured exercise.
    sol::table mat = lua["materials"];
    sol::table aud = lua["audio"];
    sol::table inp = lua["input"];
    InvokeProtected(
        lua, mat["load_shader"],
        {sol::make_object(lua, fdp.ConsumeRandomLengthString(16)), MakeAdversarialValue(lua, fdp, &env, 1)});
    InvokeProtected(lua, mat["create"],
                    {MakeAdversarialValue(lua, fdp, &env, 2), MakeAdversarialValue(lua, fdp, &env, 1)});
    InvokeProtected(lua, mat["set_param"],
                    {MakeAdversarialValue(lua, fdp, &env, 2), sol::make_object(lua, fdp.ConsumeRandomLengthString(12)),
                     MakeAdversarialValue(lua, fdp, &env, 1), MakeAdversarialValue(lua, fdp, &env, 2)});
    InvokeProtected(lua, mat["set_uniform_block"],
                    {MakeAdversarialValue(lua, fdp, &env, 2), MakeAdversarialValue(lua, fdp, &env, 2),
                     MakeAdversarialValue(lua, fdp, &env, 2)});
    InvokeProtected(lua, mat["set_bloom"], {MakeAdversarialValue(lua, fdp, &env, 1)});
    InvokeProtected(lua, mat["set_world_post_process"],
                    {MakeAdversarialValue(lua, fdp, &env, 2), MakeAdversarialValue(lua, fdp, &env, 2)});

    InvokeProtected(lua, aud["play_stems"],
                    {sol::make_object(lua, "grp"), MakeAdversarialValue(lua, fdp, &env, 1),
                     MakeAdversarialValue(lua, fdp, &env, 1)});
    InvokeProtected(lua, aud["set_bus_volume"],
                    {sol::make_object(lua, fdp.ConsumeBool() ? "sfx" : fdp.ConsumeRandomLengthString(8)),
                     MakeAdversarialValue(lua, fdp, &env, 2)});
    InvokeProtected(lua, aud["duck_bus"],
                    {sol::make_object(lua, "music"), MakeAdversarialValue(lua, fdp, &env, 2),
                     MakeAdversarialValue(lua, fdp, &env, 2)});

    InvokeProtected(lua, inp["set_bindings"],
                    {MakeAdversarialValue(lua, fdp, &env, 1), MakeAdversarialValue(lua, fdp, &env, 1)});
    InvokeProtected(lua, inp["get_bindings"], {MakeAdversarialValue(lua, fdp, &env, 2)});
    InvokeProtected(lua, inp["is_mouse_down"], {MakeAdversarialValue(lua, fdp, &env, 2)});
    InvokeProtected(lua, inp["gamepad_stick_xy"],
                    {sol::make_object(lua, fdp.ConsumeBool() ? "left" : fdp.ConsumeRandomLengthString(8)),
                     MakeAdversarialValue(lua, fdp, &env, 2)});
    InvokeProtected(lua, inp["rumble"],
                    {MakeAdversarialValue(lua, fdp, &env, 2), MakeAdversarialValue(lua, fdp, &env, 2),
                     MakeAdversarialValue(lua, fdp, &env, 2)});
  } else if (domain == 5) {
    // DevModule UI previewer + panels/watches + GameModule settings + log_table.
    sol::table dev = lua["dev"];
    sol::table setTbl = lua["settings"];
    const std::string xml = fdp.ConsumeRandomLengthString(256);
    const std::string oss = fdp.ConsumeRandomLengthString(128);
    InvokeProtected(lua, dev["preview_inline_ui"], {sol::make_object(lua, xml), sol::make_object(lua, oss)});
    InvokeProtected(lua, dev["audit_ui"], {});
    InvokeProtected(lua, dev["audit_ui_json"], {});
    InvokeProtected(lua, dev["inspect_ui_contract"], {sol::make_object(lua, xml)});
    InvokeProtected(
        lua, dev["set_ui_mock_field"],
        {sol::make_object(lua, fdp.ConsumeRandomLengthString(16)), MakeAdversarialValue(lua, fdp, &env, 1)});
    InvokeProtected(
        lua, dev["resize_ui_mock_array"],
        {sol::make_object(lua, fdp.ConsumeRandomLengthString(16)), MakeAdversarialValue(lua, fdp, &env, 2)});
    InvokeProtected(
        lua, dev["set_ui_param"],
        {sol::make_object(lua, fdp.ConsumeRandomLengthString(16)), MakeAdversarialValue(lua, fdp, &env, 2)});
    InvokeProtected(lua, dev["set_ui_viewport"],
                    {MakeAdversarialValue(lua, fdp, &env, 2), MakeAdversarialValue(lua, fdp, &env, 2)});
    InvokeProtected(lua, dev["register_panel"], {sol::make_object(lua, "p"), MakeAdversarialValue(lua, fdp, &env, 1)});
    InvokeProtected(lua, dev["unmount_preview_ui"], {});

    const std::string key = fdp.ConsumeRandomLengthString(16);
    InvokeProtected(lua, setTbl["define"], {sol::make_object(lua, key), MakeAdversarialValue(lua, fdp, &env, 1)});
    InvokeProtected(lua, setTbl["set"], {sol::make_object(lua, key), MakeAdversarialValue(lua, fdp, &env, 2)});
    InvokeProtected(lua, setTbl["get"], {sol::make_object(lua, key)});
    InvokeProtected(lua, setTbl["get_all"], {});
    InvokeProtected(lua, setTbl["reset_all"], {});
    InvokeProtected(lua, lua["log_table"], {MakeAdversarialValue(lua, fdp, &env, 1)});
  } else {
    // Component usertype getters/setters/methods on TextLabel, ColorGrid, UIButton, Lifetime, Position, Rotation,
    // Scale.
    ScopedInstructionHook hook(lua.lua_state());
    ScopedAllocBudget allocGuard(lua.lua_state(), kFuzzLuaAllocLimitBytes);
    lua["fv"] = MakeAdversarialValue(lua, fdp, &env, 1);
    lua["fs"] = fdp.ConsumeRandomLengthString(32);
    lua["fn"] = MakeAdversarialValue(lua, fdp, &env, 2);
    (void)lua.safe_script(R"LUA(
      local ent = load_entity({
        name = fs,
        tag = fs,
        components = {
          transform = { position = { x = 1, y = 2 }, scale = fn, rotation = fn, pivot = { x = 0.5, y = 0.5 } },
          text_label = { text = fs, font_id = "f", wrap_width = fn, alignment = fs, color = fv },
          color_grid = { cell_size = fn, blend_mode = fs, color1 = fv, color2 = fv },
          ui_button = { is_active = true, on_click = function() return 1 end, hover_color = fv },
          ui_layout_box = { width = fn, height = fn, padding = fv, margin = fv },
          ui_style_state = { hover = { bg_color = fv, opacity = fn, border_width = fn } },
          lifetime = { duration = fn },
        }
      })
      if ent then
        local tl = registry.try_get_text_label(ent)
        if tl then tl.text = fs; local _ = tl.alignment; tl.alignment = fs; tl.wrap_width = fn end
        local cg = registry.try_get_color_grid(ent)
        if cg then cg.cell_size = fn; cg.blend_mode = fs end
        local btn = registry.try_get_ui_button(ent)
        if btn then btn:trigger(ent) end
        local lt = registry.try_get_lifetime(ent)
        if lt then lt:extend(fn); local _ = lt.remaining_duration end
        local pos = registry.try_get_position(ent)
        if pos then pos.x = fn; pos.y = fn; pos.value = vec2.new(1, 2) end
        local rot = registry.try_get_rotation(ent)
        if rot then rot.value = fn end
      end
    )LUA",
                          sol::script_pass_on_error);
  }
}

const std::string& GetFuzzMaterialProjectDir() {
  static const std::string kDir = []() {
    const auto p = std::filesystem::temp_directory_path() /
                   ("octarine_fuzz_lua_mat_" + std::to_string(static_cast<long long>(getpid())));
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
    std::filesystem::create_directories(p / "shaders", ec);
    {
      std::ofstream cfgOut(p / "config.ini", std::ios::binary);
      cfgOut << "[Game]\nTitle=FuzzMat\nStartupScript=main.lua\nBaseWidth=320\nBaseHeight=180\n";
      std::ofstream mslOut(p / "shaders" / "mat_fx.frag.msl", std::ios::binary);
      mslOut << "// fuzz msl\n";
    }
    std::atexit([]() {
      const auto dir = std::filesystem::temp_directory_path() /
                       ("octarine_fuzz_lua_mat_" + std::to_string(static_cast<long long>(getpid())));
      std::error_code cleanupEc;
      std::filesystem::remove_all(dir, cleanupEc);
    });
    return p.string();
  }();
  return kDir;
}

void WriteFuzzMaterialSidecar(const std::string& body) {
  const auto p = std::filesystem::path(GetFuzzMaterialProjectDir()) / "shaders" / "mat_fx.shader.json";
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  if (out) {
    out.write(body.data(), static_cast<std::streamsize>(body.size()));
  }
}

void FuzzMaterialsLuaPipeline(FuzzedDataProvider& fdp) {
  static constexpr const char kRichMeta[] = R"JSON({
    "schema_version": 1, "name": "mat_fx", "source": "shaders/mat_fx.slang",
    "resources": { "num_samplers": 3, "num_uniform_buffers": 1 },
    "samplers": [
      { "name": "u_sprite", "binding": 0, "role": "primary" },
      { "name": "u_lut", "binding": 1, "role": "extra", "extra_slot": 0 },
      { "name": "u_noise", "binding": 2, "role": "extra", "extra_slot": 1 }
    ],
    "uniform_buffers": [{ "binding": 0, "size": 192, "fields": [
      { "name": "f1", "type": "float", "offset": 0, "size": 4 },
      { "name": "i1", "type": "int", "offset": 4, "size": 4 },
      { "name": "v2", "type": "vec2", "offset": 8, "size": 8 },
      { "name": "v4", "type": "vec4", "offset": 16, "size": 16 },
      { "name": "iv2", "type": "ivec2", "offset": 32, "size": 8 },
      { "name": "u1", "type": "uint", "offset": 40, "size": 4 },
      { "name": "iv4", "type": "ivec4", "offset": 48, "size": 16 },
      { "name": "uv2", "type": "uvec2", "offset": 64, "size": 8 },
      { "name": "uv4", "type": "uvec4", "offset": 80, "size": 16 },
      { "name": "m4", "type": "mat4", "offset": 96, "size": 64 }
    ]}]
  })JSON";
  static constexpr const char kReloadMeta[] = R"JSON({
    "schema_version": 1, "name": "mat_fx", "source": "shaders/mat_fx.slang",
    "resources": { "num_samplers": 2, "num_uniform_buffers": 1 },
    "samplers": [
      { "name": "u_sprite", "binding": 0, "role": "primary" },
      { "name": "u_lut", "binding": 1, "role": "extra", "extra_slot": 0 }
    ],
    "uniform_buffers": [{ "binding": 0, "size": 64, "fields": [
      { "name": "v4", "type": "vec4", "offset": 0, "size": 16 },
      { "name": "f1", "type": "float", "offset": 16, "size": 4 },
      { "name": "i1", "type": "int", "offset": 20, "size": 4 }
    ]}]
  })JSON";

  const std::string sidecar = fdp.ConsumeBool() ? std::string(kRichMeta) : fdp.ConsumeRandomLengthString(512);
  WriteFuzzMaterialSidecar(sidecar);

  FuzzLuaEnv env(false);
  sol::state& lua = env.lua;
  Registry* reg = env.ctx.GetRegistry();
  GameConfig cfg;
  if (cfg.LoadConfigFromFile(GetFuzzMaterialProjectDir())) {
    cfg.GetEngineOptions().headless = true;
    reg->Get<AssetManager>().LoadGameConfig(cfg);
  }

  sol::table mat = lua["materials"];
  InvokeProtected(lua, mat["is_supported"], {});
  InvokeProtected(lua, mat["load_shader"], {sol::make_object(lua, "")});
  sol::table loadOpts = lua.create_table();
  loadOpts["path"] = fdp.ConsumeBool() ? std::string("shaders/mat_fx") : fdp.ConsumeRandomLengthString(24);
  if (fdp.ConsumeBool()) loadOpts["samplers"] = MakeAdversarialValue(lua, fdp, &env, 2);
  if (fdp.ConsumeBool()) loadOpts["num_samplers"] = MakeAdversarialValue(lua, fdp, &env, 2);
  if (fdp.ConsumeBool()) loadOpts["uniform_buffers"] = MakeAdversarialValue(lua, fdp, &env, 2);
  if (fdp.ConsumeBool()) loadOpts["num_uniform_buffers"] = MakeAdversarialValue(lua, fdp, &env, 2);
  if (fdp.ConsumeBool()) loadOpts["entrypoint"] = MakeAdversarialValue(lua, fdp, &env, 2);
  if (fdp.ConsumeBool()) {
    InvokeProtected(lua, mat["load_shader"], {sol::make_object(lua, "mat_fx"), loadOpts});
  } else {
    InvokeProtected(lua, mat["load_shader"],
                    {sol::make_object(lua, "mat_fx"), sol::make_object(lua, "shaders/mat_fx"), loadOpts});
  }

  // Also ensure the known-valid shader is loaded so create/set_param/plan paths run deeply.
  auto& matReg = reg->Get<MaterialRegistry>();
  const auto sh =
      matReg.FindShader("mat_fx") != 0 ? matReg.FindShader("mat_fx") : matReg.LoadShader("mat_fx", "shaders/mat_fx");
  if (sh == 0) return;

  // Build an adversarial material property table for materials.create(sh, opts).
  sol::table createOpts = lua.create_table();
  for (int s = 0; s < 4 && fdp.remaining_bytes() > 0; ++s) {
    if (fdp.ConsumeBool()) {
      createOpts["texture_" + std::to_string(s)] = fdp.ConsumeBool() ? sol::make_object(lua, "tex_" + std::to_string(s))
                                                                     : MakeAdversarialValue(lua, fdp, &env, 2);
      createOpts["scale_mode_" + std::to_string(s)] =
          fdp.ConsumeBool() ? sol::make_object(lua, "linear") : MakeAdversarialValue(lua, fdp, &env, 2);
    }
  }
  sol::table texturesTbl = lua.create_table();
  static constexpr std::array<const char*, 4> kSamplerKeys = {"u_lut", "u_noise", "u_sprite", "missing_s"};
  for (const char* k : kSamplerKeys) {
    if (fdp.ConsumeBool() && fdp.remaining_bytes() > 0) {
      texturesTbl[k] = fdp.ConsumeBool() ? sol::make_object(lua, "tex_asset") : MakeAdversarialValue(lua, fdp, &env, 2);
    }
  }
  createOpts["textures"] = texturesTbl;

  sol::table paramsTbl = lua.create_table();
  static constexpr std::array<const char*, 12> kParamKeys = {"f1",  "i1",  "v2",  "v4", "iv2",   "u1",
                                                             "iv4", "uv2", "uv4", "m4", "bogus", ""};
  const uint8_t nParams = fdp.ConsumeIntegralInRange<uint8_t>(0, 10);
  for (uint8_t i = 0; i < nParams && fdp.remaining_bytes() > 0; ++i) {
    const char* key = kParamKeys[fdp.ConsumeIntegralInRange<std::size_t>(0, kParamKeys.size() - 1)];
    paramsTbl[key] = MakeAdversarialValue(lua, fdp, &env, 1);
  }
  createOpts["params"] = paramsTbl;
  InvokeProtected(lua, mat["create"], {sol::make_object(lua, static_cast<int>(sh)), createOpts});

  const auto matId = matReg.IsValidMaterial(1U) ? MaterialRegistry::MaterialId{1U} : matReg.CreateMaterial(sh);
  if (matId == 0) return;

  const uint8_t ops = fdp.ConsumeIntegralInRange<uint8_t>(1, 12);
  for (uint8_t i = 0; i < ops && fdp.remaining_bytes() > 0; ++i) {
    const uint8_t kind = fdp.ConsumeIntegralInRange<uint8_t>(0, 11);
    const char* pKey = kParamKeys[fdp.ConsumeIntegralInRange<std::size_t>(0, kParamKeys.size() - 1)];
    if (kind == 0) {
      InvokeProtected(lua, mat["set_param"],
                      {sol::make_object(lua, static_cast<int>(matId)), sol::make_object(lua, pKey),
                       MakeAdversarialValue(lua, fdp, &env, 1)});
    } else if (kind == 1) {
      InvokeProtected(lua, mat["set_param"],
                      {sol::make_object(lua, static_cast<int>(matId)), sol::make_object(lua, pKey),
                       MakeAdversarialValue(lua, fdp, &env, 2), MakeAdversarialValue(lua, fdp, &env, 2)});
    } else if (kind == 2) {
      InvokeProtected(lua, mat["set_param"],
                      {sol::make_object(lua, static_cast<int>(matId)), sol::make_object(lua, pKey),
                       MakeAdversarialValue(lua, fdp, &env, 2), MakeAdversarialValue(lua, fdp, &env, 2),
                       MakeAdversarialValue(lua, fdp, &env, 2), MakeAdversarialValue(lua, fdp, &env, 2)});
    } else if (kind == 3) {
      const char* sKey = kSamplerKeys[fdp.ConsumeIntegralInRange<std::size_t>(0, kSamplerKeys.size() - 1)];
      InvokeProtected(
          lua, mat["set_param_texture"],
          {sol::make_object(lua, static_cast<int>(matId)), sol::make_object(lua, sKey),
           sol::make_object(lua, fdp.ConsumeRandomLengthString(12)), MakeAdversarialValue(lua, fdp, &env, 2)});
    } else if (kind == 4) {
      InvokeProtected(
          lua, mat["set_texture"],
          {sol::make_object(lua, static_cast<int>(matId)),
           sol::make_object(lua, fdp.ConsumeIntegralInRange<int>(-2, 6)),
           sol::make_object(lua, fdp.ConsumeRandomLengthString(12)), MakeAdversarialValue(lua, fdp, &env, 2)});
    } else if (kind == 5) {
      InvokeProtected(lua, mat["set_uniform"],
                      {sol::make_object(lua, static_cast<int>(matId)),
                       sol::make_object(lua, fdp.ConsumeIntegralInRange<int>(-4, 272)),
                       MakeAdversarialValue(lua, fdp, &env, 2), MakeAdversarialValue(lua, fdp, &env, 2),
                       MakeAdversarialValue(lua, fdp, &env, 2), MakeAdversarialValue(lua, fdp, &env, 2)});
    } else if (kind == 6) {
      InvokeProtected(lua, mat["set_uniform_block"],
                      {sol::make_object(lua, static_cast<int>(matId)), MakeAdversarialValue(lua, fdp, &env, 2),
                       MakeAdversarialValue(lua, fdp, &env, 2), MakeAdversarialValue(lua, fdp, &env, 2),
                       MakeAdversarialValue(lua, fdp, &env, 2)});
    } else if (kind == 7) {
      WriteFuzzMaterialSidecar(fdp.ConsumeBool() ? std::string(kReloadMeta) : fdp.ConsumeRandomLengthString(256));
      const sol::object shArg =
          fdp.ConsumeBool() ? sol::make_object(lua, static_cast<int>(sh)) : sol::make_object(lua, "mat_fx");
      InvokeProtected(lua, mat["reload_shader"], {shArg});
    } else if (kind == 8) {
      const int slotOrOff = fdp.ConsumeIntegralInRange<int>(-1, 3);
      InvokeProtected(lua, mat["set_uniform_float"],
                      {sol::make_object(lua, static_cast<int>(matId)), sol::make_object(lua, slotOrOff),
                       sol::make_object(lua, fdp.ConsumeFloatingPoint<float>())});
      InvokeProtected(lua, mat["set_uniform_vec2"],
                      {sol::make_object(lua, static_cast<int>(matId)), sol::make_object(lua, slotOrOff),
                       sol::make_object(lua, fdp.ConsumeFloatingPoint<float>()),
                       sol::make_object(lua, fdp.ConsumeFloatingPoint<float>())});
      InvokeProtected(lua, mat["set_uniform_vec4"],
                      {sol::make_object(lua, static_cast<int>(matId)), sol::make_object(lua, slotOrOff),
                       sol::make_object(lua, fdp.ConsumeFloatingPoint<float>()),
                       sol::make_object(lua, fdp.ConsumeFloatingPoint<float>()),
                       sol::make_object(lua, fdp.ConsumeFloatingPoint<float>()),
                       sol::make_object(lua, fdp.ConsumeFloatingPoint<float>())});
    } else if (kind == 9) {
      InvokeProtected(lua, mat["set_param"],
                      {sol::make_object(lua, static_cast<int>(matId)), sol::make_object(lua, "uv4"),
                       sol::make_object(lua, fdp.ConsumeIntegralInRange<int>(-2, 1000)),
                       sol::make_object(lua, fdp.ConsumeIntegralInRange<int>(-2, 1000)),
                       sol::make_object(lua, fdp.ConsumeIntegralInRange<int>(-2, 1000)),
                       sol::make_object(lua, fdp.ConsumeIntegralInRange<int>(-2, 1000))});
    } else if (kind == 10) {
      const int layer = fdp.ConsumeIntegralInRange<int>(-1, 4);
      InvokeProtected(lua, mat["set_layer_material"],
                      {sol::make_object(lua, layer), sol::make_object(lua, static_cast<int>(matId))});
      InvokeProtected(lua, mat["get_layer_material"], {sol::make_object(lua, layer)});
      InvokeProtected(lua, mat["set_post_process"], {sol::make_object(lua, static_cast<int>(matId))});
      InvokeProtected(lua, mat["get_post_process"], {});
      InvokeProtected(lua, mat["get_world_post_process"], {});
      InvokeProtected(lua, mat["set_bloom_enabled"], {sol::make_object(lua, fdp.ConsumeBool())});
    } else {
      InvokeProtected(lua, mat["clone"], {sol::make_object(lua, static_cast<int>(matId))});
      InvokeProtected(lua, mat["clone"], {sol::make_object(lua, 0)});
      InvokeProtected(lua, mat["destroy"], {sol::make_object(lua, 0)});
      InvokeProtected(lua, mat["set_bloom"], {MakeAdversarialValue(lua, fdp, &env, 1)});
      InvokeProtected(lua, mat["set_world_post_process"],
                      {sol::make_object(lua, static_cast<int>(matId)), MakeAdversarialValue(lua, fdp, &env, 2)});
    }
  }

  const MaterialPlan plan = matReg.PlanMaterial(matId);
  if (plan.Ok()) {
    assert(plan.samplerBindingCount <= MaterialRegistry::kMaxExtraSamplers);
    assert(plan.uniformUploadSize <= MaterialRegistry::kMaxUniformBytes);
    assert((plan.uniformUploadSize % 16U) == 0U);
  }
  InvokeProtected(lua, mat["destroy"], {sol::make_object(lua, static_cast<int>(matId))});
  InvokeProtected(lua, mat["clear"], {});
}

// Mode 4/5: Grammar/Snippet Fuzzer (executes mutated Lua scripts against full Octarine surface)
void FuzzLuaSnippet(FuzzedDataProvider& fdp) {
  FuzzLuaEnv env(true);
  sol::state& lua = env.lua;
  const std::string script = fdp.ConsumeRemainingBytesAsString();
  if (script.empty()) {
    return;
  }

  // Reject binary bytecode chunks (Lua 5.5 bytecode verifier is outside Octarine's binding scope
  // and untrusted Lua scripts are always loaded in text mode "t").
  if (script[0] == '\x1b') {
    return;
  }

  sol::environment sandbox(lua, sol::create, lua.globals());
  ScopedInstructionHook hook(lua.lua_state(), kFuzzInstructionLimit);
  ScopedAllocBudget allocGuard(lua.lua_state(), kFuzzLuaAllocLimitBytes);

  sol::load_result chunk = lua.load(script, "@fuzz", sol::load_mode::text);
  if (!chunk.valid()) {
    return;
  }
  sol::protected_function fn = chunk;
  sol::set_environment(sandbox, fn);
  const sol::protected_function_result res = fn();
  (void)res;

  CleanFuzzSandboxSaveDir();
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size == 0 || size > kMaxInputBytes) {
    return 0;
  }

  EnsureOneTimeInit();
  octarine::AngleUnits::Set(octarine::AngleUnit::Degrees);
  ThreadPool::SetForceSerial(false);

  FuzzedDataProvider fdp(data, size);
  const uint8_t mode = fdp.ConsumeIntegralInRange<uint8_t>(0, 8);
  switch (mode) {
    case 0:
      FuzzSerializerAndCodec(fdp);
      break;
    case 1:
      FuzzParticlePresetLoader(fdp);
      break;
    case 2:
      FuzzEntityLoaderAndComponents(fdp);
      break;
    case 3:
      FuzzStructuredModuleApis(fdp);
      break;
    case 4:
    case 5:
      FuzzTypedSubsystemChains(fdp);
      break;
    case 6:
      FuzzMaterialsLuaPipeline(fdp);
      break;
    default:
      // Modes 7 and 8: Grammar / Snippet fuzzer.
      FuzzLuaSnippet(fdp);
      break;
  }

  Logger::ClearHistory();
  return 0;
}
