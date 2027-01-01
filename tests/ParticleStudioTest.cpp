#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sol/sol.hpp>
#include <string>
#include <system_error>
#include <vector>

#include "Components/CameraComponents.h"
#include "Debug/DebugMenuRegistry.h"
#include "ECS/Entity.h"
#include "ECS/Registry.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "General/Utf8Path.h"
#include "Lua/Bindings/ParticleEmitterLuaBinding.h"
#include "Lua/HotReload/ParticleEffectHotReload.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/Modules/DevModuleLuaBinding.h"
#include "Lua/Modules/RegisterAllModules.h"
#include "Lua/Particles/ParticlePresetLoader.h"
#include "Renderer/RenderQueue.h"
#include "Systems/Particles/ParticleEffectDef.h"
#include "Systems/Particles/ParticleTypes.h"
#include "Systems/Particles/ParticleWorld.h"
#include "TestHarness.h"

#ifndef OCTARINE_SHIPPED
#include "Debug/Panels/ParticleStudioStorage.h"
#endif

#if defined(OCTARINE_WITH_IMGUI) && !defined(OCTARINE_SHIPPED)
#include "Debug/Panels/DebugParticleInspectorPanel.h"
#include "Systems/RenderDebugGUISystem.h"
#endif

namespace {

using octarine::particles::EffectAuthoringData;
using octarine::particles::EffectId;
using octarine::particles::EmitterLayerDef;
using octarine::particles::LoadPresetsFromFile;
using octarine::particles::ParticleEffectDef;
using octarine::particles::ParticleEffectHotReload;
using octarine::particles::ParticleWorld;
using octarine::test::Check;
using octarine::test::CheckEq;

#ifndef OCTARINE_SHIPPED

[[nodiscard]] bool NearlyEqual(const float a, const float b, const float eps = 1e-2F) noexcept {
  return std::abs(a - b) <= eps;
}

void SetupCameraAndConfig(Registry& registry) {
  GameConfig cfg;
  cfg.windowWidth = 1280;
  cfg.windowHeight = 720;
  registry.Set<GameConfig>(cfg);

  CameraComponent cam{};
  cam.viewport = {0.0F, 0.0F, 1280.0F, 720.0F};
  cam.zoom = 1.0F;
  registry.Set<CameraComponent>(cam);
}

void WriteTextFile(const std::filesystem::path& path, const std::string& content) {
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

class MinimalLuaBindingContext final : public LuaBindingContext {
 public:
  explicit MinimalLuaBindingContext(Registry* reg) : registry_(reg) {}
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
  std::string GetSaveDataPath() override { return {}; }
  void RequestQuit() override {}

 private:
  Registry* registry_ = nullptr;
  EngineContext engineCtx_{};
};

#if defined(OCTARINE_WITH_IMGUI)
void TestCleanViewportInvariantAndOpenForEffect() {
  std::cout << "[ParticleStudio] Clean Viewport Invariant & OpenParticleStudioForEffect\n";
  Registry registry;
  registry.Set<octarine::debug::DebugMenuRegistry>(octarine::debug::DebugMenuRegistry());
  auto& world = registry.Set<ParticleWorld>(ParticleWorld(8U, 2U));

  RenderDebugGUISystem::EnsureBuiltInsInstalled(registry);

  const auto& debugReg = registry.Get<octarine::debug::DebugMenuRegistry>();
  const auto* panel = debugReg.FindPanel("engine.particle_inspector");
  Check(panel != nullptr, "EnsureBuiltInsInstalled registers engine.particle_inspector");
  if (panel != nullptr) {
    Check(!panel->isOpen, "engine.particle_inspector defaults to closed (Clean Viewport Invariant)");
    CheckEq(panel->category, std::string("World"), "engine.particle_inspector category is World");
    CheckEq(panel->title, std::string("Particle Studio"), "engine.particle_inspector title is Particle Studio");
    CheckEq(panel->shortcut, std::string("Ctrl+Shift+P"), "engine.particle_inspector shortcut is Ctrl+Shift+P");
  }

  ParticleEffectDef def = ParticleEffectDef::MakeDefault();
  def.layerCount = 1U;
  def.layers[0] = EmitterLayerDef::MakeDefault();
  def.layers[0].burstCount = 8U;
  const EffectId fxId = world.Effects().UpsertEffect("studio_open_fx", def);
  const Entity target = registry.CreateEntity();

  octarine::debug::OpenParticleStudioForEffect(registry, fxId, target);
  Check(debugReg.IsPanelOpen("engine.particle_inspector"),
        "OpenParticleStudioForEffect opens engine.particle_inspector with target entity");

  octarine::debug::OpenParticleStudioForEffect(registry, fxId);
  Check(debugReg.IsPanelOpen("engine.particle_inspector"),
        "OpenParticleStudioForEffect keeps panel open when called with default Entity");

  registry.ValidateInvariants();
}
#endif

void TestHotReloadSuppressNextReloadPath() {
  std::cout << "[ParticleStudio] ParticleEffectHotReload::SuppressNextReload(path)\n";
  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "oct_particle_studio_suppress_test";
  std::error_code ec;
  std::filesystem::remove_all(tmpDir, ec);
  std::filesystem::create_directories(tmpDir, ec);
  const std::filesystem::path presetPath = tmpDir / "suppress_test.particles.lua";

  WriteTextFile(presetPath, R"lua(
return {
  suppress_fx = {
    version = 1,
    clock = "sim",
    layers = {
      {
        name = "core",
        burst_count = 6,
        lifetime = { 1.0, 1.0 },
        size = { 4.0, 4.0 },
        color_gradient = {
          { 0.0, { 1.0, 0.0, 0.0, 1.0 } },
          { 1.0, { 1.0, 0.0, 0.0, 0.0 } },
        },
      },
    },
  },
}
)lua");

  ParticleWorld world(8U, 2U);
  const auto loadRes = LoadPresetsFromFile(world, nullptr, octarine::PathToUtf8(presetPath));
  Check(loadRes.ok && loadRes.loadedCount == 1U, "Initial preset loads cleanly");
  const EffectId fxId = world.Effects().FindEffect("suppress_fx");
  Check(fxId.IsValid(), "suppress_fx EffectId valid");

  ParticleEffectHotReload hotReload;
  hotReload.WatchFile(octarine::PathToUtf8(presetPath), /*sceneScoped=*/false);
  CheckEq(hotReload.ReloadCount(), 0ULL, "Initial reloadCount is 0");

  // Simulate an atomic self-save via temp file + rename + mtime advance.
  const auto mtime0 = std::filesystem::last_write_time(presetPath, ec);
  const std::filesystem::path atomicTmp = tmpDir / "suppress_test.particles.lua.tmp";
  WriteTextFile(atomicTmp, R"lua(
return {
  suppress_fx = {
    version = 1,
    clock = "sim",
    layers = {
      {
        name = "core",
        burst_count = 6,
        lifetime = { 1.0, 1.0 },
        size = { 4.0, 4.0 },
        color_gradient = {
          { 0.0, { 0.0, 1.0, 0.0, 1.0 } },
          { 1.0, { 0.0, 1.0, 0.0, 0.0 } },
        },
      },
    },
  },
}
)lua");
  std::filesystem::last_write_time(atomicTmp, mtime0 + std::chrono::seconds(5), ec);
  std::filesystem::rename(atomicTmp, presetPath, ec);
  Check(!ec, "Atomic rename succeeded");

  // Exercise std::filesystem::path overload with a non-canonical lexical segment.
  const std::filesystem::path unnormalizedPath = tmpDir / "." / "suppress_test.particles.lua";
  hotReload.SuppressNextReload(unnormalizedPath);

  CheckEq(hotReload.PollNow(world, nullptr), 0U, "Suppressed atomic save produces 0 reloads");
  CheckEq(hotReload.ReloadCount(), 0ULL, "Suppressed atomic save leaves reloadCount at 0");
  const ParticleEffectDef* defAfterSuppress = world.Effects().GetEffect(fxId);
  Check(defAfterSuppress != nullptr && NearlyEqual(defAfterSuppress->layers[0].colorLut.Sample(0.0F).r, 1.0F),
        "Suppressed save does not overwrite in-memory LUT");

  // Subsequent external edit must be detected cleanly and update the LUT.
  WriteTextFile(presetPath, R"lua(
return {
  suppress_fx = {
    version = 1,
    clock = "sim",
    layers = {
      {
        name = "core",
        burst_count = 6,
        lifetime = { 1.0, 1.0 },
        size = { 8.0, 8.0 },
        color_gradient = {
          { 0.0, { 0.0, 0.2, 1.0, 1.0 } },
          { 1.0, { 0.0, 0.2, 1.0, 0.0 } },
        },
      },
    },
  },
}
)lua");
  std::filesystem::last_write_time(presetPath, mtime0 + std::chrono::seconds(10), ec);

  CheckEq(hotReload.PollNow(world, nullptr), 1U, "Subsequent external edit triggers exactly 1 reload");
  CheckEq(hotReload.ReloadCount(), 1ULL, "reloadCount increments to 1 on external edit");
  const ParticleEffectDef* defAfterEdit = world.Effects().GetEffect(fxId);
  Check(defAfterEdit != nullptr && NearlyEqual(defAfterEdit->layers[0].colorLut.Sample(0.0F).b, 1.0F),
        "External edit updates baked 65-sample color LUT");

  std::filesystem::remove_all(tmpDir, ec);
}

void TestSaveParticleEffectsToFileMultiEffectSafety() {
  std::cout << "[ParticleStudio] SaveParticleEffectsToFile Multi-Effect Safety\n";
  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "oct_particle_studio_save_test";
  std::error_code ec;
  std::filesystem::remove_all(tmpDir, ec);
  std::filesystem::create_directories(tmpDir, ec);
  const std::filesystem::path bundlePath = tmpDir / "shared_bundle.particles.lua";

  WriteTextFile(bundlePath, R"lua(
return {
  sibling_alpha = {
    version = 1,
    clock = "sim",
    layers = {
      {
        name = "alpha_core",
        burst_count = 6,
        lifetime = { 0.5, 0.8 },
        size = { 4.0, 6.0 },
        color_gradient = {
          { 0.0, { 1.0, 0.1, 0.1, 1.0 } },
          { 1.0, { 0.5, 0.0, 0.0, 0.0 } },
        },
      },
    },
  },
  sibling_beta = {
    version = 1,
    clock = "unscaled",
    layers = {
      {
        name = "beta_shards",
        burst_count = 12,
        lifetime = { 0.6, 1.0 },
        size = { 8.0, 10.0 },
        height_2_5d = {
          z = { 4.0, 8.0 },
          vz = { 90.0, 140.0 },
          gravity_z = -420.0,
          restitution = 0.5,
          ground_friction = 0.7,
          shadow = true,
          shadow_alpha = 0.4,
        },
        color_gradient = {
          { 0.0, { 0.1, 0.3, 1.0, 1.0 } },
          { 1.0, { 0.0, 0.1, 0.5, 0.0 } },
        },
      },
    },
  },
}
)lua");

  // Backdate baseline mtime so the atomic save is guaranteed to advance mtime on all filesystems.
  const auto initialMtime = std::filesystem::last_write_time(bundlePath, ec);
  std::filesystem::last_write_time(bundlePath, initialMtime - std::chrono::seconds(10), ec);

  ParticleWorld world(8U, 4U);
  const auto loadRes = LoadPresetsFromFile(world, nullptr, octarine::PathToUtf8(bundlePath));
  Check(loadRes.ok && loadRes.loadedCount == 2U, "Both sibling effects loaded from shared file");

  const EffectId alphaId = world.Effects().FindEffect("sibling_alpha");
  const EffectId betaId = world.Effects().FindEffect("sibling_beta");
  Check(alphaId.IsValid() && betaId.IsValid(), "Both sibling EffectIds resolved");

  ParticleEffectHotReload hotReload;
  hotReload.WatchFile(octarine::PathToUtf8(bundlePath), /*sceneScoped=*/false);

  // Mutate sibling_alpha only, keeping sibling_beta untouched.
  ParticleEffectDef mutatedAlpha = *world.Effects().GetEffect(alphaId);
  EffectAuthoringData mutatedAuth = *world.Effects().GetAuthoring(alphaId);
  const std::string targetSourcePath = mutatedAuth.sourcePath;
  Check(!targetSourcePath.empty(), "Loaded authoring preserves targetSourcePath");

  mutatedAlpha.layers[0].burstCount = 24U;
  mutatedAuth.layers[0].colorGradient = {
      octarine::particles::ColorKeyframe{0.0F, SDL_FColor{0.1F, 0.9F, 0.2F, 1.0F}},
      octarine::particles::ColorKeyframe{1.0F, SDL_FColor{0.0F, 0.4F, 0.1F, 0.0F}},
  };
  static_cast<void>(world.Effects().UpsertEffect("sibling_alpha", mutatedAlpha, mutatedAuth));
  world.Effects().BakeLuts(alphaId);

  const octarine::debug::SaveParticleFileResult saveRes =
      octarine::debug::SaveParticleEffectsToFile(world, targetSourcePath, &hotReload, octarine::PathToUtf8(tmpDir));
  Check(saveRes.ok, "SaveParticleEffectsToFile succeeds cleanly within sandbox root");
  CheckEq(saveRes.savedCount, 2U, "SaveParticleEffectsToFile writes both sibling effects");
  Check(saveRes.error.empty(), "SaveParticleEffectsToFile reports empty error on success");
  Check(!world.Effects().GetAuthoring(alphaId)->dirty && !world.Effects().GetAuthoring(betaId)->dirty,
        "SaveParticleEffectsToFile clears dirty flags on all saved sibling effects");

  // Traversal & sandbox escape must be rejected cleanly
  const auto travRes = octarine::debug::SaveParticleEffectsToFile(
      world, octarine::PathToUtf8(tmpDir / ".." / "escape.particles.lua"), &hotReload, octarine::PathToUtf8(tmpDir));
  Check(!travRes.ok, "SaveParticleEffectsToFile rejects '..' path traversal");
  const auto escapeRes = octarine::debug::SaveParticleEffectsToFile(world, targetSourcePath, &hotReload,
                                                                    octarine::PathToUtf8(tmpDir / "other_root"));
  Check(!escapeRes.ok, "SaveParticleEffectsToFile rejects target outside sandboxRoot");

  CheckEq(hotReload.PollNow(world, nullptr), 0U, "HotReload suppresses self-save mtime advance");
  CheckEq(hotReload.ReloadCount(), 0ULL, "HotReload reloadCount stays 0 after suppressed save");

  // Reload into a fresh ParticleWorld to verify lossless round-trip parity for both siblings.
  ParticleWorld freshWorld(8U, 4U);
  const auto rtRes = LoadPresetsFromFile(freshWorld, nullptr, octarine::PathToUtf8(bundlePath));
  Check(rtRes.ok && rtRes.loadedCount == 2U, "Fresh world reloads both saved sibling effects");

  const EffectId rtAlphaId = freshWorld.Effects().FindEffect("sibling_alpha");
  const EffectId rtBetaId = freshWorld.Effects().FindEffect("sibling_beta");
  const ParticleEffectDef* rtAlpha = freshWorld.Effects().GetEffect(rtAlphaId);
  const ParticleEffectDef* rtBeta = freshWorld.Effects().GetEffect(rtBetaId);
  Check(rtAlpha != nullptr && rtBeta != nullptr, "Both sibling effects present after round-trip reload");
  if (rtAlpha != nullptr && rtBeta != nullptr) {
    CheckEq(rtAlpha->layers[0].burstCount, 24U, "Mutated sibling_alpha burstCount persisted");
    Check(NearlyEqual(rtAlpha->layers[0].colorLut.Sample(0.0F).g, 0.9F, 0.03F),
          "Mutated sibling_alpha color gradient persisted");
    CheckEq(rtBeta->layers[0].burstCount, 12U, "Untouched sibling_beta burstCount preserved");
    Check(rtBeta->clock == octarine::particles::EmitterClock::Unscaled, "Untouched sibling_beta clock preserved");
    Check(rtBeta->layers[0].hasHeight && rtBeta->layers[0].drawShadow,
          "Untouched sibling_beta 2.5D height and shadow preserved");
    Check(NearlyEqual(rtBeta->layers[0].colorLut.Sample(0.0F).b, 1.0F, 0.03F),
          "Untouched sibling_beta color gradient preserved");
  }

  std::filesystem::remove_all(tmpDir, ec);
}

void TestComputeParticlePreviewLayerMask() {
  std::cout << "[ParticleStudio] ComputeParticlePreviewLayerMask\n";
  using octarine::debug::ComputeParticlePreviewLayerMask;

  CheckEq(ComputeParticlePreviewLayerMask(0U, 0U, 0U), static_cast<std::uint8_t>(0U),
          "layerCount 0 yields 0 mask for empty solo/mute");
  CheckEq(ComputeParticlePreviewLayerMask(0U, 0xFFU, 0xFFU), static_cast<std::uint8_t>(0U),
          "layerCount 0 masks out all bits");

  bool allCombinationsMatch = true;
  for (std::uint8_t layerCount = 1U; layerCount <= 8U; ++layerCount) {
    const auto validMask =
        (layerCount == 8U) ? static_cast<std::uint8_t>(0xFFU) : static_cast<std::uint8_t>((1U << layerCount) - 1U);

    // Verify high bits beyond layerCount are masked off cleanly.
    const std::uint8_t allSoloAllMute = ComputeParticlePreviewLayerMask(layerCount, 0xFFU, 0xFFU);
    if (allSoloAllMute != validMask) {
      allCombinationsMatch = false;
    }
    const std::uint8_t noSoloNoMute = ComputeParticlePreviewLayerMask(layerCount, 0U, 0U);
    if (noSoloNoMute != validMask) {
      allCombinationsMatch = false;
    }

    for (std::uint32_t solo = 0U; solo <= validMask; ++solo) {
      for (std::uint32_t mute = 0U; mute <= validMask; ++mute) {
        const auto s = static_cast<std::uint8_t>(solo);
        const auto m = static_cast<std::uint8_t>(mute);
        const auto expected = (s != 0U) ? static_cast<std::uint8_t>(s & validMask)
                                        : static_cast<std::uint8_t>(validMask & static_cast<std::uint8_t>(~m));
        if (ComputeParticlePreviewLayerMask(layerCount, s, m) != expected) {
          allCombinationsMatch = false;
        }
      }
    }
  }
  Check(allCombinationsMatch, "All soloMask x muteMask combinations across 1..8 layers match specification");

  // Explicit spot checks for solo-overrides-mute and high-bit stripping.
  CheckEq(ComputeParticlePreviewLayerMask(3U, 0xF5U, 0xFFU), static_cast<std::uint8_t>(0x05U),
          "Solo overrides mute and strips high bits above layerCount");
  CheckEq(ComputeParticlePreviewLayerMask(3U, 0x00U, 0xF2U), static_cast<std::uint8_t>(0x05U),
          "Empty solo respects mute and strips high bits above layerCount");
}

void TestDevPreviewParticleLuaApi() {
  std::cout << "[ParticleStudio] dev.preview_particle Headless Lua API\n";
  Registry registry;
  SetupCameraAndConfig(registry);
  auto& world = registry.Set<ParticleWorld>(ParticleWorld(32U, 8U));
  registry.Set<RenderQueue>(RenderQueue(256U));

  world.SetReducedFlash(false);
  world.SetQualityTier(3U);
  world.SetBudgetScale(1.0F);
  world.SetSeed(99999U);
  const std::uint32_t rngBefore = world.RngState();

  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::table, sol::lib::string);
  MinimalLuaBindingContext ctx(&registry);
  LuaModuleBinding<ParticlesModule>::install(lua, ctx);
  LuaModuleBinding<DevModule>::install(lua, ctx);

  const auto scriptResult = lua.safe_script(R"lua(
    local fx_id = particles.define("studio_preview_fx", {
      version = 1,
      clock = "sim",
      layers = {
        {
          name = "core",
          quality_min_tier = 0,
          burst_count = 16,
          emission_rate = 30.0,
          lifetime = { 0.8, 1.0 },
          speed = { 20.0, 60.0 },
          size = { 6.0, 8.0 },
          blend_mode = "add",
          reduced_flash = { count_scale = 0.5, alpha_scale = 0.5, blend_mode = "blend" },
        },
        {
          name = "accent",
          quality_min_tier = 2,
          burst_count = 8,
          lifetime = { 0.8, 1.0 },
          speed = { 10.0, 30.0 },
          size = { 4.0, 5.0 },
          blend_mode = "blend",
        },
      },
    })
    assert(fx_id > 0, "effect defined")

    local opts = {
      frames = 20,
      dt = 1.0 / 60.0,
      seed = 4242,
      reduced_flash = true,
      quality_tier = 1,
      budget_scale = 0.5,
      burst_opts = {
        radius = 12.0,
        intensity = 1.0,
        scale = 1.25,
        speed_scale = 0.8,
        dir = 0.5,
        tint = { 0.8, 0.9, 1.0, 0.9 },
      },
    }

    local r1 = dev.preview_particle("studio_preview_fx", opts)
    assert(r1.ok == true, "r1.ok should be true")
    assert(r1.frames_stepped == 20, "r1.frames_stepped should match requested frames")
    assert(r1.peak_active > 0, "r1.peak_active should be > 0")
    assert(r1.batches >= 1, "r1.batches should be >= 1")
    assert(r1.vertices >= 4, "r1.vertices should be >= 4")
    assert(r1.error == "", "r1.error should be empty")

    local r2 = dev.preview_particle("studio_preview_fx", opts)
    assert(r2.ok == true, "r2.ok should be true")
    assert(r2.frames_stepped == r1.frames_stepped, "deterministic frames_stepped")
    assert(r2.peak_active == r1.peak_active, "deterministic peak_active")
    assert(r2.batches == r1.batches, "deterministic batches")
    assert(r2.vertices == r1.vertices, "deterministic vertices")

    local r3 = dev.preview_particle(fx_id, {
      duration = 0.25,
      dt = 1.0 / 60.0,
      seed = 777,
      output_path = "headless_noop.png",
      burst_opts = {
        layer_mask = 1,
        attractor = { x = 640, y = 360, strength = 150, radius = 250 },
      },
    })
    assert(r3.ok == true, "r3.ok should be true for integer EffectId and headless output_path")
    assert(r3.frames_stepped == 15, "r3.frames_stepped matches duration / dt")
    assert(r3.peak_active > 0, "r3.peak_active > 0")
    assert(r3.batches >= 1, "r3.batches >= 1")

    local r_missing = dev.preview_particle("does_not_exist")
    assert(r_missing.ok == false and #r_missing.error > 0, "unknown effect returns ok=false with error")

    local r_trav = dev.preview_particle("studio_preview_fx", { frames = 2, output_path = "../escape.png" })
    assert(r_trav.ok == false and #r_trav.error > 0, "path traversal output_path rejected")

    local r_abs = dev.preview_particle("studio_preview_fx", { frames = 2, output_path = "/tmp/escape.png" })
    assert(r_abs.ok == false and #r_abs.error > 0, "absolute output_path outside sandbox rejected")

    local r_nan = dev.preview_particle("studio_preview_fx", {
      frames = 4, x = 0/0, y = 1/0,
      burst_opts = {
        angle = 0/0, dir = { 1, 0 }, tint = { r = 255, g = 128, b = 64, a = 255 },
        attractor = { x = 0/0, y = 1/0, strength = 0/0, radius = 1/0 },
      },
    })
    assert(r_nan.ok == true and r_nan.batches >= 1, "NaN/Inf preview options sanitized cleanly")
  )lua",
                                            sol::script_pass_on_error);

  if (!scriptResult.valid()) {
    const sol::error err = scriptResult;
    std::cerr << "Lua error in TestDevPreviewParticleLuaApi: " << err.what() << "\n";
  }
  Check(scriptResult.valid(), "dev.preview_particle Lua test script executed without error");
  Check(!world.ReducedFlash(), "Global ParticleWorld reducedFlash policy restored untouched");
  CheckEq(world.QualityTier(), static_cast<std::uint8_t>(3U), "Global ParticleWorld qualityTier restored untouched");
  Check(NearlyEqual(world.BudgetScale(), 1.0F, 1e-4F), "Global ParticleWorld budgetScale restored untouched");
  CheckEq(world.RngState(), rngBefore, "Global ParticleWorld PRNG state untouched");
  CheckEq(world.ActiveParticleCount(), 0U, "No stray particles leaked into live ParticleWorld");
  CheckEq(world.ActiveEmitterCount(), 0U, "No preview emitters leaked into live ParticleWorld");

  registry.ValidateInvariants();
}

void TestDevPreviewMaterialNoLeakAndSoftwareCapture() {
  std::cout << "[ParticleStudio] dev.preview_particle Software Capture & Sandbox\n";
  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "oct_particle_studio_cap_test";
  std::error_code ec;
  std::filesystem::remove_all(tmpDir, ec);
  std::filesystem::create_directories(tmpDir, ec);

  struct ScopedCleanup {
    std::filesystem::path dir;
    ~ScopedCleanup() {
      std::error_code rmEc;
      std::filesystem::remove_all(dir, rmEc);
    }
  };
  const ScopedCleanup cleanup{tmpDir};

  Registry registry;
  SetupCameraAndConfig(registry);
  [[maybe_unused]] auto& world = registry.Set<ParticleWorld>(ParticleWorld(16U, 4U));
  registry.Set<RenderQueue>(RenderQueue(256U));

  SDL_Surface* surf = SDL_CreateSurface(128, 128, SDL_PIXELFORMAT_RGBA32);
  SDL_Renderer* swRenderer = (surf != nullptr) ? SDL_CreateSoftwareRenderer(surf) : nullptr;
  Check(surf != nullptr && swRenderer != nullptr, "Software SDL_Renderer created for dev.preview_particle capture");

  class CaptureBindingContext final : public LuaBindingContext {
   public:
    CaptureBindingContext(Registry* reg, SDL_Renderer* r, std::string root)
        : reg_(reg), renderer_(r), root_(std::move(root)) {}
    [[nodiscard]] Registry* GetRegistry() const override { return reg_; }
    [[nodiscard]] SDL_Renderer* GetRenderer() const override { return renderer_; }
    EngineContext& GetContext() override { return engineCtx_; }
    void LoadScene(const std::string&) override {}
    void ReloadScene() override {}
    void StopScene() override {}
    void TrackSceneAssets(const std::vector<std::string>&) override {}
    [[nodiscard]] bool IsBakeMode() const override { return false; }
    void RecordBakeValidationFailures(int) override {}
    [[nodiscard]] std::string GetProjectPath() const override { return root_; }
    std::string GetSaveDataPath() override { return root_; }
    void RequestQuit() override {}

   private:
    Registry* reg_ = nullptr;
    SDL_Renderer* renderer_ = nullptr;
    std::string root_{};
    EngineContext engineCtx_{};
  };

  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::table, sol::lib::string);
  CaptureBindingContext ctx(&registry, swRenderer, octarine::PathToUtf8(tmpDir));
  LuaBinding<octarine::particles::ParticleEmitterAttachment>::bindUsertype(lua);
  LuaModuleBinding<ParticlesModule>::install(lua, ctx);
  LuaModuleBinding<DevModule>::install(lua, ctx);

  const auto res = lua.safe_script(R"lua(
    particles.define("cap_fx", { layers = {{ burst_count = 8, lifetime = 1.0, size = 10 }} })
    local r = dev.preview_particle("cap_fx", { frames = 4, output_path = "captures/preview.png" })
    assert(r.ok == true, "software capture succeeded: " .. tostring(r.error))
    assert(r.output_path ~= "", "output_path populated on capture")
    local bad = dev.preview_particle("cap_fx", { frames = 2, output_path = "../outside.png" })
    assert(bad.ok == false, "traversal rejected even with project root")
  )lua",
                                   sol::script_pass_on_error);
  Check(res.valid(), "Software capture preview script ran cleanly");
  Check(std::filesystem::is_regular_file(tmpDir / "captures" / "preview.png", ec),
        "dev.preview_particle wrote captured PNG inside project sandbox");

  if (swRenderer != nullptr) {
    SDL_DestroyRenderer(swRenderer);
  }
  if (surf != nullptr) {
    SDL_DestroySurface(surf);
  }

#if defined(OCTARINE_WITH_IMGUI)
  // Verify TickPausedParticleStudioPreview honors showDebugGUI == false and cleans up preview clock override
  auto& debugReg = registry.Set<octarine::debug::DebugMenuRegistry>(octarine::debug::DebugMenuRegistry());
  octarine::debug::OpenParticleStudioForEffect(registry, world.Effects().FindEffect("cap_fx"));
  world.SetStudioPreviewClockOverride(0.016F, true);
  registry.Get<GameConfig>().GetEngineOptions().showDebugGUI = false;
  Check(!octarine::debug::TickPausedParticleStudioPreview(registry, 1.0F / 60.0F),
        "TickPausedParticleStudioPreview returns false when showDebugGUI is false");
  Check(!world.HasStudioPreviewClockOverride(),
        "TickPausedParticleStudioPreview clears studioPreviewClockOverride when debug overlays are hidden");
  octarine::debug::OpenParticleStudioForEffect(registry, world.Effects().FindEffect("cap_fx"));
  world.SetStudioPreviewClockOverride(0.016F, true);
  octarine::debug::CleanupParticleStudioPreview(registry);
  Check(!world.HasStudioPreviewClockOverride(),
        "CleanupParticleStudioPreview clears studioPreviewClockOverride cleanly");
  debugReg.SetPanelOpen("engine.particle_inspector", false);
#endif
  registry.ValidateInvariants();
}

#endif  // OCTARINE_SHIPPED

}  // namespace

OCTARINE_TEST_SUITE(ParticleStudioTest) {
#ifndef OCTARINE_SHIPPED
#if defined(OCTARINE_WITH_IMGUI)
  TestCleanViewportInvariantAndOpenForEffect();
#endif
  TestHotReloadSuppressNextReloadPath();
  TestSaveParticleEffectsToFileMultiEffectSafety();
  TestComputeParticlePreviewLayerMask();
  TestDevPreviewParticleLuaApi();
  TestDevPreviewMaterialNoLeakAndSoftwareCapture();
#endif
  return octarine::test::ReportSummary("ParticleStudioTest");
}
