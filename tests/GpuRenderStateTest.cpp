// Unit and integration tests for SDL 3.4 SDL_GPURenderState custom fragment shaders,
// MaterialRegistry lifecycle, uniform buffer management, post-process material ID,
// graceful headless/non-GPU fallback, RenderKey material sorting/batching invariants,
// and Lua materials.* + set_sprite_material / get_sprite_material round-trip.

#include <SDL3/SDL.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sol/sol.hpp>
#include <string>
#include <vector>

#include "AssetManager/AssetCatalog.h"
#include "AssetManager/AssetManager.h"
#include "Components/CameraComponents.h"
#include "Components/CapsulePrimitiveComponent.h"
#include "Components/CirclePrimitiveComponent.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/LinePrimitiveComponent.h"
#include "Components/SpriteComponent.h"
#include "Components/SquarePrimitiveComponent.h"
#include "Components/TrianglePrimitiveComponent.h"
#include "Components/UIRectComponent.h"
#include "ECS/Registry.h"
#include "Engine/EngineBootstrap.h"
#include "Game/EngineContext.h"
#include "Game/Game.h"
#include "Game/GameConfig.h"
#include "General/BlendMode.h"
#include "General/Logger.h"
#include "Lua/Bindings/RegisterAllBindings.h"
#include "Lua/Modules/RegisterAllModules.h"
#include "Renderer/MaterialRegistry.h"
#include "Renderer/RenderKey.h"
#include "Renderer/RenderQueue.h"
#include "Renderer/RenderQueueStats.h"
#include "Renderer/Renderer.h"
#include "Systems/RenderCapsulePrimitiveSystem.h"
#include "Systems/RenderCirclePrimitiveSystem.h"
#include "Systems/RenderLinePrimitiveSystem.h"
#include "Systems/RenderPrimitiveSystem.h"
#include "Systems/RenderTrianglePrimitiveSystem.h"
#include "Systems/RenderUIPrimitiveSystem.h"
#include "Systems/ScriptSystem.h"
#include "TestHarness.h"

using octarine::BlendMode;
using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

bool RunLua(sol::state& lua, const std::string& script) {
  const auto res = lua.safe_script(script, sol::script_pass_on_error);
  if (!res.valid()) {
    const sol::error err = res;
    std::cerr << "    lua error: " << err.what() << "\n";
    return false;
  }
  return true;
}

void TestMaterialRegistryLifecycleAndSlotExhaustion() {
  std::cout << "[MaterialRegistry: lifecycle, clone, clear, and 255-slot exhaustion]\n";
  MaterialRegistry reg(nullptr, nullptr);
  Check(!reg.IsGpuSupported(), "headless/null renderer reports IsGpuSupported() == false");
  Check(reg.GpuDevice() == nullptr, "headless/null renderer reports GpuDevice() == nullptr");

  ShaderLoadOptions opts;
  opts.path = "shaders/palette_flash";
  opts.numSamplers = 2;
  opts.numUniformBuffers = 1;
  const auto sh1 = reg.LoadShader("palette_flash", opts);
  Check(sh1 != 0, "LoadShader returns non-zero handle in headless fallback mode");
  CheckEq(reg.FindShader("palette_flash"), sh1, "FindShader locates loaded shader");
  CheckEq(reg.LoadShader("palette_flash", "shaders/palette_flash"), sh1, "LoadShader deduplicates by shaderId");
  CheckEq(reg.FindShader("nonexistent_shader"), static_cast<MaterialRegistry::ShaderHandle>(0),
          "FindShader returns 0 for unknown shaderId");

  CheckEq(reg.CreateMaterial(static_cast<MaterialRegistry::ShaderHandle>(0)), MaterialRegistry::kDefaultMaterialId,
          "CreateMaterial(0) returns 0");
  CheckEq(reg.CreateMaterial("unknown_shader"), MaterialRegistry::kDefaultMaterialId,
          "CreateMaterial(unknown_shader) returns 0");

  const auto mat1 = reg.CreateMaterial(sh1);
  Check(mat1 >= 1, "CreateMaterial allocates valid slot >= 1");
  Check(reg.IsValidMaterial(mat1), "IsValidMaterial true for allocated slot");
  Check(!reg.IsValidMaterial(0), "IsValidMaterial false for slot 0");
  CheckEq(reg.GetMaterialShader(mat1), sh1, "GetMaterialShader matches shader handle");

  Check(reg.SetUniformVec4(mat1, 0, 1.0f, 0.5f, 0.25f, 0.75f), "SetUniformVec4 succeeds on mat1");
  Check(reg.SetMaterialTexture(mat1, 0, "lut_undead", SDL_SCALEMODE_NEAREST), "SetMaterialTexture slot 0 succeeds");

  const auto cloned = reg.CloneMaterial(mat1);
  Check(cloned >= 1 && cloned != mat1, "CloneMaterial allocates distinct slot");
  CheckEq(reg.GetMaterialShader(cloned), sh1, "cloned material preserves shader handle");

  std::uint32_t clonedUniformSize = 0;
  const std::uint8_t* clonedBytes = reg.GetUniformBytes(cloned, &clonedUniformSize);
  Check(clonedBytes != nullptr && clonedUniformSize >= 16u, "cloned material preserves uniform buffer");
  if (clonedBytes != nullptr) {
    float vals[4]{};
    std::memcpy(vals, clonedBytes, sizeof(vals));
    Check(std::abs(vals[0] - 1.0f) < 1e-5f && std::abs(vals[1] - 0.5f) < 1e-5f && std::abs(vals[2] - 0.25f) < 1e-5f &&
              std::abs(vals[3] - 0.75f) < 1e-5f,
          "cloned uniform values match source material");
  }

  Check(reg.DestroyMaterial(cloned), "DestroyMaterial succeeds on cloned slot");
  Check(!reg.IsValidMaterial(cloned), "destroyed slot is no longer valid");
  Check(!reg.DestroyMaterial(cloned), "DestroyMaterial returns false on already-destroyed slot");
  Check(!reg.DestroyMaterial(0), "DestroyMaterial(0) is a safe no-op returning false");

  // Allocate remaining slots up to 255 total active custom materials (slots 1..255).
  std::size_t allocatedCount = 1;  // mat1 is already active
  for (std::size_t i = 0; i < 300; ++i) {
    const auto m = reg.CreateMaterial("palette_flash");
    if (m == 0) {
      break;
    }
    ++allocatedCount;
  }
  CheckEq(allocatedCount, static_cast<std::size_t>(255), "MaterialRegistry allocates all 255 custom slots (1..255)");
  CheckEq(reg.CreateMaterial(sh1), MaterialRegistry::kDefaultMaterialId,
          "CreateMaterial returns 0 when all 255 slots are exhausted");

  // Free one slot and verify reuse.
  Check(reg.DestroyMaterial(mat1), "DestroyMaterial frees mat1 when full");
  const auto reused = reg.CreateMaterial(sh1);
  Check(reused != 0, "CreateMaterial reuses freed slot after exhaustion");

  reg.SetPostProcessMaterial(reused);
  CheckEq(reg.GetPostProcessMaterial(), reused, "SetPostProcessMaterial stores material ID");

  reg.ClearMaterials();
  Check(!reg.IsValidMaterial(reused), "ClearMaterials invalidates custom slots");
  CheckEq(reg.GetPostProcessMaterial(), MaterialRegistry::kDefaultMaterialId,
          "ClearMaterials resets post-process material ID to 0");
}

void TestMaterialUniformUpdatesAndBounds() {
  std::cout << "[MaterialRegistry: SetUniformFloat, SetUniformVec2, SetUniformVec4, SetUniformBytes]\n";
  MaterialRegistry reg(nullptr, nullptr);
  const auto sh = reg.LoadShader("pixel_outline", "shaders/pixel_outline");
  const auto mat = reg.CreateMaterial(sh);
  Check(mat != 0, "created material for uniform tests");

  // Float write at offset 0 and offset 4
  Check(reg.SetUniformFloat(mat, 0, 2.5f), "SetUniformFloat at offset 0");
  Check(reg.SetUniformFloat(mat, 4, 9.0f), "SetUniformFloat at offset 4");
  // Unaligned Vec2 write at offset 4 must fail (std140 requires 8-byte alignment)
  Check(!reg.SetUniformVec2(mat, 4, 1.0f, 2.0f), "SetUniformVec2 rejects unaligned offset 4");
  // Vec2 write at 8-byte aligned offset 8
  Check(reg.SetUniformVec2(mat, 8, 3.5f, 4.5f), "SetUniformVec2 at offset 8");
  // Vec4 write at offset 16
  Check(reg.SetUniformVec4(mat, 16, 0.1f, 0.2f, 0.3f, 0.4f), "SetUniformVec4 at offset 16");

  std::uint32_t size = 0;
  const std::uint8_t* raw = reg.GetUniformBytes(mat, &size);
  Check(raw != nullptr && size >= 32u, "GetUniformBytes returns non-null and size >= 32");
  if (raw != nullptr) {
    float f[8]{};
    std::memcpy(f, raw, sizeof(f));
    Check(std::abs(f[0] - 2.5f) < 1e-5f, "float at offset 0 matches");
    Check(std::abs(f[1] - 9.0f) < 1e-5f, "float at offset 4 matches");
    Check(std::abs(f[2] - 3.5f) < 1e-5f && std::abs(f[3] - 4.5f) < 1e-5f, "vec2 at offset 8 matches");
    Check(std::abs(f[4] - 0.1f) < 1e-5f && std::abs(f[5] - 0.2f) < 1e-5f && std::abs(f[6] - 0.3f) < 1e-5f &&
              std::abs(f[7] - 0.4f) < 1e-5f,
          "vec4 at offset 16 matches");
  }

  // Raw bytes write at offset 32
  const std::array<float, 4> block = {10.0f, 20.0f, 30.0f, 40.0f};
  Check(reg.SetUniformBytes(mat, 32, block.data(), sizeof(block)), "SetUniformBytes 16B at offset 32");
  raw = reg.GetUniformBytes(mat, &size);
  Check(raw != nullptr && size >= 48u, "uniform size expands to cover 48B");

  // Out-of-bounds and invalid slot checks
  Check(!reg.SetUniformFloat(0, 0, 1.0f), "SetUniformFloat rejects material 0");
  Check(!reg.SetUniformFloat(mat, 256, 1.0f), "SetUniformFloat rejects offset >= kMaxUniformBytes (256)");
  Check(!reg.SetUniformVec4(mat, 244, 1.0f, 2.0f, 3.0f, 4.0f), "SetUniformVec4 rejects write exceeding 256B");
  Check(reg.SetUniformVec4(mat, 240, 1.0f, 2.0f, 3.0f, 4.0f), "SetUniformVec4 accepts final aligned row at 240");
  Check(!reg.SetUniformBytes(mat, 240, block.data(), 32), "SetUniformBytes rejects write exceeding 256B");
  Check(!reg.SetMaterialTexture(mat, 4, "some_tex"), "SetMaterialTexture rejects slot >= kMaxExtraSamplers (4)");
}

void TestSoftwareFallbackAndBindResetSafety() {
  std::cout << "[MaterialRegistry: graceful software SDL_Renderer fallback and Bind/Reset safety]\n";
  SDL_Surface* surf = SDL_CreateSurface(64, 64, SDL_PIXELFORMAT_RGBA32);
  SDL_Renderer* swRenderer = surf != nullptr ? SDL_CreateSoftwareRenderer(surf) : nullptr;
  Check(swRenderer != nullptr, "created software SDL_Renderer");
  if (swRenderer == nullptr) {
    SDL_DestroySurface(surf);
    return;
  }

  AssetManager assets;
  MaterialRegistry matReg(swRenderer, &assets);
  Check(!matReg.IsGpuSupported(), "software SDL_Renderer reports IsGpuSupported() == false");

  const auto sh = matReg.LoadShader("palette_flash", "shaders/palette_flash");
  const auto mat = matReg.CreateMaterial(sh);
  Check(mat != 0, "CreateMaterial succeeds on software renderer fallback");
  Check(matReg.SetUniformVec4(mat, 0, 1.0f, 1.0f, 1.0f, 1.0f), "SetUniformVec4 succeeds on software fallback");

  // BindMaterial and ResetMaterial must safely no-op without crashing on a software renderer.
  matReg.BindMaterial(swRenderer, mat);
  matReg.BindMaterial(swRenderer, 0);
  matReg.ResetMaterial(swRenderer);
  matReg.SetPostProcessMaterial(mat);

  Renderer renderer;
  renderer.SetMaterialRegistry(&matReg);
  Check(renderer.CreateScene(swRenderer, 64, 64), "Renderer::CreateScene on software renderer");
  RenderQueue rq(32);
  auto& sq = rq.EmplaceSquare(0, 0.0f, nullptr, BlendMode::Blend, 0, mat);
  sq.destRect = {4.0f, 4.0f, 16.0f, 16.0f};
  sq.color = {255, 128, 64, 255};
  rq.Sort();

  renderer.BeginScene(swRenderer);
  renderer.DrawQueue(rq, swRenderer);
  renderer.EndScene(swRenderer, true);
  Check(true, "Renderer::DrawQueue and EndScene with custom materialId execute safely on software renderer");

  // Exercise ApplyFullscreenPass, CompositeSceneToWindow (with postMat), CaptureScene (with postMat), and resize.
  Check(!renderer.ApplyFullscreenPass(swRenderer, 0), "ApplyFullscreenPass rejects materialId 0");
  Check(renderer.ApplyFullscreenPass(swRenderer, mat), "ApplyFullscreenPass succeeds on software renderer");
  const SDL_FRect compositeRect{0.0f, 0.0f, 64.0f, 64.0f};
  renderer.CompositeSceneToWindow(swRenderer, &compositeRect);
  const auto capturePath = std::filesystem::temp_directory_path() / "octarine_gpu_test_capture.bmp";
  Check(renderer.CaptureScene(swRenderer, capturePath.string()), "CaptureScene with post-process succeeds");
  std::error_code capEc;
  std::filesystem::remove(capturePath, capEc);
  Check(renderer.EnsureSceneTargetSize(swRenderer, 32, 32), "EnsureSceneTargetSize recreates scene & drops post tex");

  renderer.DestroyScene();
  matReg.Shutdown();
  SDL_DestroyRenderer(swRenderer);
  SDL_DestroySurface(surf);
}

void TestRenderKeyMaterialSortingAndBatchingInvariants() {
  std::cout << "[RenderKey & RenderQueue: material sorting, layer default material, and batch stats]\n";
  alignas(64) char matTexA[64]{};
  alignas(64) char matTexB[64]{};
  auto* texA = reinterpret_cast<SDL_Texture*>(matTexA);
  auto* texB = reinterpret_cast<SDL_Texture*>(matTexB);

  // Precedence: layer > depthBand > materialId > type > blendMode > batchKey
  const std::uint64_t kLayer0Mat2 = RenderKey::ComputeSortKey(0, 0.0f, RenderableType::SPRITE, texA, 0, 2);
  const std::uint64_t kLayer1Mat0 = RenderKey::ComputeSortKey(1, 0.0f, RenderableType::SPRITE, texA, 0, 0);
  Check(kLayer1Mat0 > kLayer0Mat2, "layer outranks materialId");

  const std::uint64_t kBand0Mat5 = RenderKey::ComputeSortKey(0, 0.0f, RenderableType::SPRITE, texA, 0, 5);
  const std::uint64_t kBand1Mat1 = RenderKey::ComputeSortKey(0, 32.0f, RenderableType::SPRITE, texA, 0, 1);
  Check(kBand1Mat1 > kBand0Mat5, "depthBand outranks materialId");

  const std::uint64_t kMat1AddTexB = RenderKey::ComputeSortKey(0, 0.0f, RenderableType::TILE_CHUNK, texB,
                                                               static_cast<std::uint8_t>(BlendMode::Add), 1);
  const std::uint64_t kMat2BlendTexA =
      RenderKey::ComputeSortKey(0, 0.0f, RenderableType::SPRITE, texA, static_cast<std::uint8_t>(BlendMode::Blend), 2);
  Check(kMat2BlendTexA > kMat1AddTexB, "materialId outranks type, blendMode, and texture hash within a depthBand");

  // Alternating materials coalescing within a band
  RenderQueue rq(128);
  for (int i = 0; i < 32; ++i) {
    const auto matId = static_cast<std::uint8_t>((i % 4) + 1);
    auto& sp = rq.EmplaceSprite(0, 0.0f, texA, BlendMode::Blend, 0, matId);
    sp.texture = texA;
  }
  rq.Sort();

  int materialTransitions = 0;
  std::uint8_t prevMat = rq.begin()->materialId;
  for (const RenderKey& key : rq) {
    if (key.materialId != prevMat) {
      Check(key.materialId > prevMat, "materials sorted in ascending materialId order");
      ++materialTransitions;
      prevMat = key.materialId;
    }
  }
  CheckEq(materialTransitions, 3, "32 sprites across 4 alternating materials sort into 4 contiguous material runs");

  const auto stats = AnalyzeRenderQueue(rq);
  CheckEq(stats.commandCount, static_cast<std::size_t>(32), "32 commands analyzed");
  CheckEq(stats.drawBatches, static_cast<std::size_t>(4), "4 materials produce 4 draw batches after sort");
  CheckEq(stats.materialSwitches, static_cast<std::size_t>(3), "3 material switches tracked in RenderQueueStats");

  // Layer default material inheritance and per-entity override
  rq.Clear();
  rq.SetLayerMaterial(2, 7);
  CheckEq(rq.GetLayerMaterial(2), static_cast<std::uint8_t>(7), "GetLayerMaterial returns configured layer material");
  auto& inheritedSp = rq.EmplaceSprite(2, 0.0f, texA, BlendMode::Blend, 0, 0);
  inheritedSp.texture = texA;
  auto& overriddenSp = rq.EmplaceSprite(2, 0.0f, texA, BlendMode::Blend, 0, 9);
  overriddenSp.texture = texA;

  auto it = rq.begin();
  CheckEq(it->materialId, static_cast<std::uint8_t>(7), "materialId=0 inherits layer's defaultMaterialId (7)");
  ++it;
  CheckEq(it->materialId, static_cast<std::uint8_t>(9), "explicit materialId=9 overrides layer's defaultMaterialId");
}

void TestLuaMaterialsAndSpriteMaterialBindings() {
  std::cout << "[Lua: materials.* module and sprite.material_id / set_sprite_material round-trip]\n";
  Game game;
  auto* reg = game.GetRegistry();
  reg->Set<GameConfig>(GameConfig{});
  reg->Set<EngineContext>(EngineContext{});
  sol::state& lua = game.GetLua();
  engine_bootstrap::InstallLuaLibraries(lua);
  engine_bootstrap::InstallCoreSingletons(*reg, reg->Get<EngineContext>(), 640, 360, true, &lua);
  RegisterAllLuaBindings();
  ScriptSystem scriptSystem;
  scriptSystem.CreateLuaBindings(lua);
  RegisterAllLuaModules(lua, game);

  const bool luaOk = RunLua(lua, R"LUA(
    sup = materials.is_supported()
    sh_pal = materials.load_shader("palette_flash", {
      path = "shaders/palette_flash",
      samplers = 2,
      uniform_buffers = 1,
    })
    sh_out = materials.load_shader("pixel_outline", "shaders/pixel_outline")

    mat_a = materials.create(sh_pal, { texture_0 = "lut_undead", scale_mode_0 = "nearest" })
    mat_b = materials.create("pixel_outline")
    tex_ok = materials.set_texture(mat_a, 1, "lut_alt", "linear")

    u_f_ok = materials.set_uniform_float(mat_a, 0, 0.75)
    u_v2_ok = materials.set_uniform_vec2(mat_a, 8, 1.5, 2.5)
    u_v4_ok = materials.set_uniform_vec4(mat_a, 16, 0.1, 0.2, 0.3, 0.4)
    u_alias_ok = materials.set_uniform(mat_b, 0, 1.0, 0.5, 0.25, 1.0)
    u_blk_ok = materials.set_uniform_block(mat_b, 4.0, 5.0, 6.0, 7.0)

    mat_clone = materials.clone(mat_a)

    materials.set_post_process(mat_b)
    pp_before = materials.get_post_process()

    materials.set_layer_material(3, mat_a)
    layer3_mat = materials.get_layer_material(3)

    ent = load_entity({
      components = {
        sprite = {
          texture_asset_id = "hero_idle",
          width = 16,
          height = 16,
          layer = 1,
          material_id = mat_a,
        }
      }
    })
    ent_mat_init = get_sprite_material(ent)
    sp_comp = registry.get_sprite(ent)
    comp_mat_init = sp_comp and sp_comp.material_id or -1

    set_sprite_material(ent, mat_b)
    ent_mat_after_fn = get_sprite_material(ent)

    if sp_comp then
      sp_comp.material_id = 999 -- clamps to 255
    end
    ent_mat_clamped_hi = get_sprite_material(ent)
    set_sprite_material(ent, -10) -- clamps to 0
    ent_mat_clamped_lo = get_sprite_material(ent)

    del_ok = materials.destroy(mat_clone)
    del_again = materials.destroy(mat_clone)
    materials.clear()
    pp_after_clear = materials.get_post_process()
    layer3_after_clear = materials.get_layer_material(3)
  )LUA");
  Check(luaOk, "Lua materials.* and sprite material script executed cleanly");
  if (!luaOk) {
    return;
  }

  CheckEq(lua["sup"].get_or(true), false, "materials.is_supported() is false in headless unit test");
  Check(lua["sh_pal"].get_or(0) > 0, "materials.load_shader with opts table returns non-zero handle");
  Check(lua["sh_out"].get_or(0) > 0, "materials.load_shader with path string returns non-zero handle");
  const int matA = lua["mat_a"].get_or(0);
  const int matB = lua["mat_b"].get_or(0);
  Check(matA >= 1 && matB >= 1 && matA != matB, "materials.create returns distinct valid material IDs");
  CheckEq(lua["tex_ok"].get_or(false), true, "materials.set_texture returns true");
  CheckEq(lua["u_f_ok"].get_or(false), true, "materials.set_uniform_float returns true");
  CheckEq(lua["u_v2_ok"].get_or(false), true, "materials.set_uniform_vec2 returns true");
  CheckEq(lua["u_v4_ok"].get_or(false), true, "materials.set_uniform_vec4 returns true");
  CheckEq(lua["u_alias_ok"].get_or(false), true, "materials.set_uniform alias returns true");
  CheckEq(lua["u_blk_ok"].get_or(false), true, "materials.set_uniform_block returns true");
  Check(lua["mat_clone"].get_or(0) > 0, "materials.clone returns valid material ID");
  CheckEq(lua["pp_before"].get_or(-1), matB, "materials.get_post_process matches set_post_process");
  CheckEq(lua["layer3_mat"].get_or(-1), matA, "materials.get_layer_material matches set_layer_material");
  CheckEq(lua["ent_mat_init"].get_or(-1), matA, "SpriteComponent fromLua parses material_id");
  CheckEq(lua["comp_mat_init"].get_or(-1), matA, "sprite_component.material_id property reads materialId");
  CheckEq(lua["ent_mat_after_fn"].get_or(-1), matB, "set_sprite_material updates SpriteComponent.materialId");
  CheckEq(lua["ent_mat_clamped_hi"].get_or(-1), 255, "sprite_component.material_id clamps >255 to 255");
  CheckEq(lua["ent_mat_clamped_lo"].get_or(-1), 0, "set_sprite_material clamps <0 to 0");
  CheckEq(lua["del_ok"].get_or(false), true, "materials.destroy returns true for active material");
  CheckEq(lua["del_again"].get_or(true), false, "materials.destroy returns false when already destroyed");
  CheckEq(lua["pp_after_clear"].get_or(-1), 0, "materials.clear resets post_process to 0");
  CheckEq(lua["layer3_after_clear"].get_or(-1), 0, "materials.clear resets layer materials to 0");
  reg->ValidateInvariants();
  Check(true, "Registry invariants hold after Lua material & sprite mutations");
}

void TestLuaPrimitiveMaterialBindings() {
  std::cout << "[Lua: primitive components material_id and set_primitive_material / get_primitive_material]\n";
  Game game;
  auto* reg = game.GetRegistry();
  reg->Set<GameConfig>(GameConfig{});
  reg->Set<EngineContext>(EngineContext{});
  sol::state& lua = game.GetLua();
  engine_bootstrap::InstallLuaLibraries(lua);
  engine_bootstrap::InstallCoreSingletons(*reg, reg->Get<EngineContext>(), 640, 360, true, &lua);
  RegisterAllLuaBindings();
  ScriptSystem scriptSystem;
  scriptSystem.CreateLuaBindings(lua);
  RegisterAllLuaModules(lua, game);

  const bool luaOk = RunLua(lua, R"LUA(
    ent_sq = load_entity({ components = { square = { width = 10, height = 10, material_id = 5 } } })
    ent_circ = load_entity({ components = { circle = { radius = 8, material_id = 6 } } })
    ent_line = load_entity({ components = { line = { start = { x = 0, y = 0 }, ["end"] = { x = 5, y = 5 }, material_id = 7 } } })
    ent_tri = load_entity({ components = { triangle = { p1 = { x = 0, y = 0 }, p2 = { x = 4, y = 0 }, p3 = { x = 2, y = 4 }, material_id = 300 } } })
    ent_cap = load_entity({ components = { capsule = { start = { x = 0, y = 0 }, ["end"] = { x = 4, y = 0 }, radius = 2, material_id = -5 } } })
    ent_sq_default = load_entity({ components = { square = { width = 4, height = 4 } } })
    ent_none = load_entity({ components = { position = { x = 1, y = 2 } } })

    -- Dynamic registry.add_* + registry.try_get_* parity
    ent_dyn = load_entity({ components = { position = { x = 0, y = 0 } } })
    dyn_sq = registry.add_square(ent_dyn, { width = 8, height = 8, material_id = 14 })
    dyn_sq_mat = registry.try_get_square(ent_dyn).material_id
    ent_dyn_def = load_entity({ components = { position = { x = 0, y = 0 } } })
    registry.add_circle(ent_dyn_def)
    dyn_circ_def = registry.try_get_circle(ent_dyn_def).material_id

    sq_mat_init = get_primitive_material(ent_sq)
    circ_mat_init = get_primitive_material(ent_circ)
    line_mat_init = get_primitive_material(ent_line)
    tri_mat_init = get_primitive_material(ent_tri)
    cap_mat_init = get_primitive_material(ent_cap)
    sq_def_init = get_primitive_material(ent_sq_default)
    none_mat = get_primitive_material(ent_none)

    registry.get_square(ent_sq).material_id = 42
    registry.get_circle(ent_circ).material_id = 999
    registry.get_line(ent_line).material_id = -9
    registry.get_triangle(ent_tri).material_id = 17
    registry.get_capsule(ent_cap).material_id = 23

    sq_mat_prop = registry.get_square(ent_sq).material_id
    circ_mat_prop = registry.get_circle(ent_circ).material_id
    line_mat_prop = registry.get_line(ent_line).material_id
    tri_mat_prop = registry.get_triangle(ent_tri).material_id
    cap_mat_prop = registry.get_capsule(ent_cap).material_id

    set_primitive_material(ent_sq, 44)
    set_primitive_material(ent_circ, 55)
    set_primitive_material(ent_line, 66)
    set_primitive_material(ent_tri, 500)
    set_primitive_material(ent_cap, -12)
    set_primitive_material(ent_none, 10)

    ent_multi = load_entity({ components = { square = { width = 4, height = 4 }, circle = { radius = 2 } } })
    set_primitive_material(ent_multi, 33)
    multi_sq_mat = registry.get_square(ent_multi).material_id
    multi_circ_mat = registry.get_circle(ent_multi).material_id

    sq_mat_fn = get_primitive_material(ent_sq)
    circ_mat_fn = get_primitive_material(ent_circ)
    line_mat_fn = get_primitive_material(ent_line)
    tri_mat_fn = get_primitive_material(ent_tri)
    cap_mat_fn = get_primitive_material(ent_cap)
    none_mat_after = get_primitive_material(ent_none)

    ent_txt = load_entity({ components = { text_label = { text = "Hello", font_id = "f", material_id = 27 } } })
    txt_mat_init = get_text_material(ent_txt)
    set_text_material(ent_txt, 38)
    txt_mat_fn = get_text_material(ent_txt)
    registry.get_text_label(ent_txt).material_id = 49
    txt_mat_prop = registry.get_text_label(ent_txt).material_id
    registry.get_text_label(ent_txt).material_id = 300
    txt_mat_high = registry.get_text_label(ent_txt).material_id
    registry.get_text_label(ent_txt).material_id = -5
    txt_mat_low = registry.get_text_label(ent_txt).material_id

    materials.set_bloom({ extract = 1, blur_h = 2, blur_v = 3, composite = 4, scale = 0/0, enabled = true })
  )LUA");
  Check(luaOk, "Lua primitive material bindings script executed cleanly");
  if (!luaOk) return;
  CheckEq(lua["txt_mat_init"].get_or(-1), 27, "text_label fromLua parses material_id");
  CheckEq(lua["txt_mat_fn"].get_or(-1), 38, "set_text_material updates text_label");
  CheckEq(lua["txt_mat_prop"].get_or(-1), 49, "text_label_component.material_id read/write");
  CheckEq(lua["txt_mat_high"].get_or(-1), 255, "text_label_component.material_id clamps >255 to 255");
  CheckEq(lua["txt_mat_low"].get_or(-1), 0, "text_label_component.material_id clamps <0 to 0");
  if (const auto* matReg = reg->TryGet<MaterialRegistry>()) {
    Check(std::abs(matReg->GetBloomConfig().resolutionScale - 0.5F) < 1e-6F,
          "materials.set_bloom falls back to 0.5 on non-finite NaN scale");
  }

  CheckEq(lua["sq_mat_init"].get_or(-1), 5, "square fromLua parses material_id");
  CheckEq(lua["circ_mat_init"].get_or(-1), 6, "circle fromLua parses material_id");
  CheckEq(lua["line_mat_init"].get_or(-1), 7, "line fromLua parses material_id");
  CheckEq(lua["tri_mat_init"].get_or(-1), 255, "triangle fromLua clamps material_id >255 to 255");
  CheckEq(lua["cap_mat_init"].get_or(-1), 0, "capsule fromLua clamps material_id <0 to 0");
  CheckEq(lua["sq_def_init"].get_or(-1), 0, "square fromLua defaults material_id to 0");
  CheckEq(lua["dyn_sq_mat"].get_or(-1), 14, "registry.add_square parses material_id");
  CheckEq(lua["dyn_circ_def"].get_or(-1), 0, "registry.add_circle defaults material_id to 0");
  CheckEq(lua["none_mat"].get_or(-1), 0, "get_primitive_material returns 0 on entity without primitive");
  CheckEq(lua["sq_mat_prop"].get_or(-1), 42, "square_primitive_component.material_id read/write");
  CheckEq(lua["circ_mat_prop"].get_or(-1), 255, "circle_primitive_component.material_id clamps >255");
  CheckEq(lua["line_mat_prop"].get_or(-1), 0, "line_primitive_component.material_id clamps <0");
  CheckEq(lua["tri_mat_prop"].get_or(-1), 17, "triangle_primitive_component.material_id read/write");
  CheckEq(lua["cap_mat_prop"].get_or(-1), 23, "capsule_primitive_component.material_id read/write");
  CheckEq(lua["sq_mat_fn"].get_or(-1), 44, "set_primitive_material updates square");
  CheckEq(lua["circ_mat_fn"].get_or(-1), 55, "set_primitive_material updates circle");
  CheckEq(lua["line_mat_fn"].get_or(-1), 66, "set_primitive_material updates line");
  CheckEq(lua["tri_mat_fn"].get_or(-1), 255, "set_primitive_material clamps >255 on triangle");
  CheckEq(lua["cap_mat_fn"].get_or(-1), 0, "set_primitive_material clamps <0 on capsule");
  CheckEq(lua["none_mat_after"].get_or(-1), 0, "set_primitive_material is safe no-op on non-primitive entity");
  CheckEq(lua["multi_sq_mat"].get_or(-1), 33, "set_primitive_material updates square on multi-primitive entity");
  CheckEq(lua["multi_circ_mat"].get_or(-1), 33, "set_primitive_material updates circle on multi-primitive entity");

  const Entity deadEnt = reg->CreateEntity();
  reg->AddComponent(deadEnt, SquarePrimitiveComponent{});
  reg->BlamEntity(deadEnt);
  lua["dead_prim"] = deadEnt;
  Check(RunLua(lua, "set_primitive_material(dead_prim, 19); dead_prim_mat = get_primitive_material(dead_prim)"),
        "set_primitive_material / get_primitive_material on dead entity runs cleanly");
  CheckEq(lua["dead_prim_mat"].get_or(-1), 0, "get_primitive_material returns 0 for dead entity");
  reg->ValidateInvariants();
}

void EmitLiveGpuTestPrimitives(Registry& reg, const std::uint8_t matId) {
  GlobalTransformComponent tf;
  tf.scale = {1.0f, 1.0f};

  RenderPrimitiveSystem sqSys;
  sqSys.Prepare(&reg);
  SquarePrimitiveComponent sq({0.0f, 0.0f}, 1, 24.0f, 24.0f);
  sq.materialId = matId;
  tf.position = {4.0f, 4.0f};
  sqSys(sq, tf);

  RenderCirclePrimitiveSystem circSys;
  circSys.Prepare(&reg);
  CirclePrimitiveComponent circ({0.0f, 0.0f}, 1, 12.0f);
  circ.materialId = matId;
  tf.position = {48.0f, 16.0f};
  circSys(circ, tf);

  RenderLinePrimitiveSystem lineSys;
  lineSys.Prepare(&reg);
  LinePrimitiveComponent line({0.0f, 0.0f}, {24.0f, 0.0f}, 1, 1.0f);
  line.materialId = matId;
  tf.position = {68.0f, 16.5f};  // 1px quad spans y=[16.0, 17.0], covering pixel center y=16.5
  lineSys(line, tf);

  RenderTrianglePrimitiveSystem triSys;
  triSys.Prepare(&reg);
  TrianglePrimitiveComponent tri({12.0f, 0.0f}, {0.0f, 24.0f}, {24.0f, 24.0f}, 1);
  tri.materialId = matId;
  tf.position = {100.0f, 4.0f};
  triSys(tri, tf);

  RenderCapsulePrimitiveSystem capSys;
  capSys.Prepare(&reg);
  CapsulePrimitiveComponent cap({0.0f, 0.0f}, {16.0f, 0.0f}, 1, 8.0f);
  cap.materialId = matId;
  tf.position = {140.0f, 16.0f};
  capSys(cap, tf);

  // Row 2: rotated world square, outlined world circle, UI square (track/fill/border) & UI pill.
  GlobalTransformComponent rotTf;
  rotTf.position = {56.0f, 36.0f};
  rotTf.pivot = {10.0f, 10.0f};
  rotTf.rotation = 0.785398f;  // 45 deg
  rotTf.scale = {1.0f, 1.0f};
  SquarePrimitiveComponent rotSq({0.0f, 0.0f}, 1, 20.0f, 20.0f);
  rotSq.materialId = matId;
  sqSys(rotSq, rotTf);

  CirclePrimitiveComponent outCirc({0.0f, 0.0f}, 1, 10.0f, {255, 255, 255, 255}, true, false, 2.0f);
  outCirc.materialId = matId;
  tf.position = {100.0f, 46.0f};
  circSys(outCirc, tf);

  reg.RegisterBulkSystem(RenderUIPrimitiveSystem());
  SquarePrimitiveComponent uiSq;
  uiSq.fillRatio = 0.5f;
  uiSq.trackColor = {200, 200, 200, 255};
  uiSq.borderThickness = 2.0f;
  uiSq.borderColor = {255, 255, 255, 255};
  uiSq.materialId = matId;
  reg.CreateEntityWithBundle(UIRectComponent(4.0f, 36.0f, 44.0f, 56.0f, 2), uiSq);

  SquarePrimitiveComponent uiPill;
  uiPill.cornerRadius = 10.0f;
  uiPill.materialId = matId;
  reg.CreateEntityWithBundle(UIRectComponent(124.0f, 36.0f, 176.0f, 56.0f, 2), uiPill);
  reg.Update(0.016f);
}

void CheckGpuShadedPixel(SDL_Surface* surf, const int x, const int y, const std::string& label) {
  Uint8 r = 0;
  Uint8 g = 0;
  Uint8 b = 0;
  Uint8 a = 0;
  Check(SDL_ReadSurfacePixel(surf, x, y, &r, &g, &b, &a), label + " pixel readback succeeded");
  // Shader writes (uv.x, uv.y, white_tex.r, 1.0) so B>=250 proves white_texture_ + custom shader ran.
  Check(b >= 250 && a >= 250, label + " executed custom GPU fragment shader with white_texture_ bound");
}

void TestLiveGpuPrimitivesCustomMaterial() {
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    std::cout << "[GPU live primitives: SKIPPED (SDL_INIT_VIDEO unavailable)]\n";
    return;
  }
  SDL_Window* win = SDL_CreateWindow("OctarineGpuPrimTest", 192, 64, SDL_WINDOW_HIDDEN);
  SDL_Renderer* gpuRen = (win != nullptr) ? SDL_CreateRenderer(win, "gpu") : nullptr;
  SDL_GPUDevice* dev = (gpuRen != nullptr) ? SDL_GetGPURendererDevice(gpuRen) : nullptr;
  if (dev == nullptr || (SDL_GetGPUShaderFormats(dev) & SDL_GPU_SHADERFORMAT_MSL) == 0U) {
    std::cout << "[GPU live primitives: SKIPPED (SDL3 GPU Metal renderer unavailable)]\n";
    if (gpuRen != nullptr) SDL_DestroyRenderer(gpuRen);
    if (win != nullptr) SDL_DestroyWindow(win);
    return;
  }
  std::cout << "[GPU live primitives: real Metal SDL_GPURenderState draw + pixel readback on all 5 primitives]\n";

  const auto tempDir = std::filesystem::temp_directory_path() / "octarine_live_gpu_prim_test";
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  std::filesystem::create_directories(tempDir / "shaders", ec);
  {
    std::ofstream out(tempDir / "shaders" / "uv_probe.frag.msl", std::ios::binary);
    out << "#include <metal_stdlib>\nusing namespace metal;\n"
        << "struct main0_out { float4 color [[color(0)]]; };\n"
        << "struct main0_in { float4 input_color [[user(locn0)]]; float2 input_uv [[user(locn1)]]; };\n"
        << "fragment main0_out main0(main0_in in [[stage_in]], texture2d<float> u_tex [[texture(0)]], "
        << "sampler u_smplr [[sampler(0)]]) {\n"
        << "  main0_out o = {};\n"
        << "  float4 t = u_tex.sample(u_smplr, in.input_uv);\n"
        << "  o.color = float4(in.input_uv.x, in.input_uv.y, t.r, 1.0);\n"
        << "  return o;\n}\n";
  }

  MaterialRegistry matReg(gpuRen, nullptr);
  Check(matReg.IsGpuSupported(), "live Metal SDL_Renderer reports IsGpuSupported() == true");
  ShaderLoadOptions opts;
  opts.path = (tempDir / "shaders" / "uv_probe.frag.msl").string();
  opts.numSamplers = 1;
  opts.numUniformBuffers = 0;
  const auto sh = matReg.LoadShader("uv_probe", opts);
  const auto mat = matReg.CreateMaterial(sh);
  Check(sh != 0 && mat != 0, "live GPU shader loaded and material created");

  Renderer renderer;
  renderer.SetMaterialRegistry(&matReg);
  Check(renderer.CreateScene(gpuRen, 192, 64), "live GPU Renderer::CreateScene succeeded");

  Registry reg;
  reg.Set<GameConfig>(GameConfig{});
  reg.Get<GameConfig>().windowWidth = 192;
  reg.Get<GameConfig>().windowHeight = 64;
  reg.Set<CameraComponent>(CameraComponent{});
  reg.Set<RenderQueue>(RenderQueue(64));
  EmitLiveGpuTestPrimitives(reg, mat);

  auto& rq = reg.Get<RenderQueue>();
  rq.Sort();
  renderer.BeginScene(gpuRen);
  renderer.DrawQueue(rq, gpuRen);
  SDL_Surface* surf = SDL_RenderReadPixels(gpuRen, nullptr);
  renderer.EndScene(gpuRen, false);
  Check(surf != nullptr, "live GPU SDL_RenderReadPixels succeeded");
  if (surf != nullptr) {
    CheckGpuShadedPixel(surf, 16, 16, "live GPU world square");
    CheckGpuShadedPixel(surf, 48, 16, "live GPU world circle");
    CheckGpuShadedPixel(surf, 80, 16, "live GPU world hairline line");
    CheckGpuShadedPixel(surf, 112, 18, "live GPU world triangle");
    CheckGpuShadedPixel(surf, 148, 16, "live GPU world capsule");
    CheckGpuShadedPixel(surf, 14, 46, "live GPU UI square fill");
    CheckGpuShadedPixel(surf, 34, 46, "live GPU UI square track");
    CheckGpuShadedPixel(surf, 66, 46, "live GPU rotated world square");
    CheckGpuShadedPixel(surf, 110, 46, "live GPU outlined world circle");
    CheckGpuShadedPixel(surf, 150, 46, "live GPU UI rounded pill");
    // Verify UV gradient across world square (x=8 near left edge vs x=24 near right edge).
    Uint8 rLeft = 0;
    Uint8 rRight = 0;
    Uint8 unused = 0;
    SDL_ReadSurfacePixel(surf, 8, 16, &rLeft, &unused, &unused, &unused);
    SDL_ReadSurfacePixel(surf, 24, 16, &rRight, &unused, &unused, &unused);
    Check(rRight > rLeft + 100, "live GPU world square UV.x increases left-to-right");
    SDL_DestroySurface(surf);
  }

  reg.ValidateInvariants();

  renderer.DestroyScene();
  matReg.Shutdown();
  SDL_DestroyRenderer(gpuRen);
  SDL_DestroyWindow(win);
  std::filesystem::remove_all(tempDir, ec);
}

void TestLiveGpuWorldPostSplitBloomAndRawTexture() {
  if (!SDL_Init(SDL_INIT_VIDEO)) return;
  SDL_Window* win = SDL_CreateWindow("OctarineGpuPostSplitTest", 128, 64, SDL_WINDOW_HIDDEN);
  SDL_Renderer* gpuRen = (win != nullptr) ? SDL_CreateRenderer(win, "gpu") : nullptr;
  SDL_GPUDevice* dev = (gpuRen != nullptr) ? SDL_GetGPURendererDevice(gpuRen) : nullptr;
  if (dev == nullptr || (SDL_GetGPUShaderFormats(dev) & SDL_GPU_SHADERFORMAT_MSL) == 0U) {
    if (gpuRen != nullptr) SDL_DestroyRenderer(gpuRen);
    if (win != nullptr) SDL_DestroyWindow(win);
    return;
  }
  std::cout << "[GPU live world-vs-HUD split + half-res bloom + raw texture sampler]\n";

  const auto tempDir = std::filesystem::temp_directory_path() / "octarine_live_gpu_split_test";
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  std::filesystem::create_directories(tempDir / "shaders", ec);
  auto writeMsl = [&](const char* name, const char* body) {
    std::ofstream out(tempDir / "shaders" / name, std::ios::binary);
    out << body;
  };
  writeMsl("copy.frag.msl",
           "#include <metal_stdlib>\nusing namespace metal;\n"
           "struct main0_out { float4 color [[color(0)]]; };\n"
           "struct main0_in { float4 c [[user(locn0)]]; float2 uv [[user(locn1)]]; };\n"
           "fragment main0_out main0(main0_in in [[stage_in]], texture2d<float> t [[texture(0)]], "
           "sampler s [[sampler(0)]]) {\n"
           "  main0_out o = {}; o.color = t.sample(s, in.uv); return o;\n}\n");
  writeMsl("world_blue.frag.msl",
           "#include <metal_stdlib>\nusing namespace metal;\n"
           "struct main0_out { float4 color [[color(0)]]; };\n"
           "struct main0_in { float4 c [[user(locn0)]]; float2 uv [[user(locn1)]]; };\n"
           "fragment main0_out main0(main0_in in [[stage_in]], texture2d<float> t [[texture(0)]], "
           "sampler s [[sampler(0)]]) {\n"
           "  float4 p = t.sample(s, in.uv);\n"
           "  main0_out o = {}; o.color = float4(p.r, p.g, 1.0, 1.0); return o;\n}\n");
  writeMsl("bloom_comp.frag.msl",
           "#include <metal_stdlib>\nusing namespace metal;\n"
           "struct main0_out { float4 color [[color(0)]]; };\n"
           "struct main0_in { float4 c [[user(locn0)]]; float2 uv [[user(locn1)]]; };\n"
           "fragment main0_out main0(main0_in in [[stage_in]], texture2d<float> t0 [[texture(0)]], "
           "sampler s0 [[sampler(0)]], texture2d<float> t1 [[texture(1)]], sampler s1 [[sampler(1)]]) {\n"
           "  float4 a = t0.sample(s0, in.uv); float4 b = t1.sample(s1, in.uv);\n"
           "  main0_out o = {}; o.color = float4(max(a.r, b.g * 0.75), max(a.g, b.g), a.b, 1.0); return o;\n}\n");

  MaterialRegistry matReg(gpuRen, nullptr);
  auto loadMsl = [&](const char* id, const char* file, const std::uint32_t samplers) {
    ShaderLoadOptions opts;
    opts.path = (tempDir / "shaders" / file).string();
    opts.numSamplers = samplers;
    opts.numUniformBuffers = 0;
    return matReg.CreateMaterial(matReg.LoadShader(id, opts));
  };
  const auto mCopy = loadMsl("copy", "copy.frag.msl", 1);
  const auto mComp = loadMsl("comp", "bloom_comp.frag.msl", 2);
  const auto mWorld = loadMsl("world_blue", "world_blue.frag.msl", 1);
  Check(mCopy != 0 && mComp != 0 && mWorld != 0, "live GPU world split shaders created");

  matReg.SetBloomConfig(MaterialRegistry::BloomConfig{mCopy, mCopy, mCopy, mComp, 97U, 0.5F, true});
  matReg.SetWorldPostProcess(mWorld, 97U);

  Renderer renderer;
  renderer.SetMaterialRegistry(&matReg);
  Check(renderer.CreateScene(gpuRen, 128, 64), "Renderer::CreateScene succeeded");

  RenderQueue rq(32);
  auto& preLine = rq.EmplaceLine(4U, 0.0f);
  preLine.start = {8.0f, 4.0f};
  preLine.end = {32.0f, 4.0f};
  preLine.thickness = 1.0f;
  preLine.color = {0, 0, 0, 255};
  auto& worldCmd = rq.EmplaceSquare(5U, 0.0f);
  worldCmd.destRect = {8.0f, 16.0f, 24.0f, 24.0f};
  worldCmd.color = {0, 255, 0, 255};
  auto& hudCmd = rq.EmplaceSquare(100U, 0.0f);
  hudCmd.destRect = {80.0f, 16.0f, 24.0f, 24.0f};
  hudCmd.color = {255, 255, 0, 255};
  auto& postLine = rq.EmplaceLine(101U, 0.0f);
  postLine.start = {80.0f, 20.0f};
  postLine.end = {104.0f, 20.0f};
  postLine.thickness = 1.0f;
  postLine.color = {0, 0, 0, 255};
  rq.Sort();

  renderer.BeginScene(gpuRen);
  renderer.DrawQueue(rq, gpuRen);
  SDL_Surface* surf = SDL_RenderReadPixels(gpuRen, nullptr);
  renderer.EndScene(gpuRen, false);
  Check(surf != nullptr, "live GPU world-split SDL_RenderReadPixels succeeded");
  if (surf != nullptr) {
    Uint8 wr = 0, wg = 0, wb = 0, wa = 0;
    Uint8 hr = 0, hg = 0, hb = 0, ha = 0;
    Uint8 lr = 0, lg = 0, lb = 0, la = 0;
    SDL_ReadSurfacePixel(surf, 20, 28, &wr, &wg, &wb, &wa);
    SDL_ReadSurfacePixel(surf, 92, 28, &hr, &hg, &hb, &ha);
    SDL_ReadSurfacePixel(surf, 92, 20, &lr, &lg, &lb, &la);
    Check(wr >= 170 && wg >= 245 && wb >= 250,
          "World layer 5 received half-res bloom (raw texture R boost from bloom G) and world post-pass");
    Check(hr >= 250 && hg >= 250 && hb <= 10, "HUD layer 100 stayed crisp yellow, isolated from world post/bloom");
    Check(lr <= 5 && lg <= 5 && lb <= 5, "Post-split HUD hairline preserved exact draw color after world post-process");
    SDL_DestroySurface(surf);
  }

  renderer.DestroyScene();
  matReg.Shutdown();
  SDL_DestroyRenderer(gpuRen);
  SDL_DestroyWindow(win);
  std::filesystem::remove_all(tempDir, ec);
}

void TestAssetCatalogShaderExtensionsAndBareFallback() {
  std::cout << "[AssetCatalog: .shader.json/.wgsl classification & bare-id fallback]\n";
  const auto tempDir = std::filesystem::temp_directory_path() / "octarine_shader_catalog_m1_test";
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  std::filesystem::create_directories(tempDir / "shaders", ec);

  auto touch = [](const std::filesystem::path& p, const char* body) {
    std::ofstream out(p, std::ios::binary);
    out << body;
  };
  touch(tempDir / "shaders" / "fx.frag.msl", "// msl");
  touch(tempDir / "shaders" / "fx.frag.wgsl", "// wgsl");
  touch(tempDir / "shaders" / "fx.shader.json", "{\"schema_version\":1}");
  touch(tempDir / "shaders" / "notes.json", "{\"ignore\":true}");
  touch(tempDir / "legacy_root.frag.msl", "// legacy");
  touch(tempDir / "config.ini", "[Game]\nTitle=ShaderTest\n");

  sol::state lua;
  AssetCatalog catalog;
  Check(catalog.ScanFilesystem(tempDir.string(), lua, std::nullopt), "ScanFilesystem succeeds on shader test dir");
  const auto* jsonEntry = catalog.Find("fx.shader.json");
  const auto* wgslEntry = catalog.Find("fx.frag.wgsl");
  Check(jsonEntry != nullptr && jsonEntry->type == AssetType::Shader,
        "fx.shader.json classified as AssetType::Shader keyed by full filename");
  Check(wgslEntry != nullptr && wgslEntry->type == AssetType::Shader,
        "fx.frag.wgsl classified as AssetType::Shader keyed by full filename");
  Check(catalog.Find("notes.json") == nullptr, "plain .json file is ignored by AssetCatalog");

  GameConfig cfg;
  cfg.LoadConfigFromFile(tempDir.string());
  AssetManager assets;
  assets.LoadGameConfig(cfg);
  MaterialRegistry reg(nullptr, &assets);
  Check(reg.LoadShader("fx", "") > 0, "default empty path resolves shaders/fx");
  Check(reg.LoadShader("legacy_root", "") > 0, "bare shader id falls back to project root with deprecation warning");

  std::filesystem::remove_all(tempDir, ec);
}

void TestUntexturedPrimitivesWithCustomMaterialOnSoftware() {
  std::cout << "[Renderer: untextured primitives with custom material (software fallback)]\n";
  SDL_Surface* surf = SDL_CreateSurface(64, 64, SDL_PIXELFORMAT_RGBA8888);
  Check(surf != nullptr, "SDL_CreateSurface succeeds");
  if (surf == nullptr) return;
  SDL_Renderer* sdlRen = SDL_CreateSoftwareRenderer(surf);
  Check(sdlRen != nullptr, "SDL_CreateSoftwareRenderer succeeds");
  if (sdlRen == nullptr) {
    SDL_DestroySurface(surf);
    return;
  }

  MaterialRegistry matReg(sdlRen, nullptr);
  const auto sh = matReg.LoadShader("solid_fx", "shaders/solid_fx");
  const auto mat = matReg.CreateMaterial(sh);

  Renderer renderer;
  renderer.SetMaterialRegistry(&matReg);
  RenderQueue rq;
  const SDL_Color white{255, 255, 255, 255};
  constexpr auto kBlend = octarine::BlendMode::Blend;
  auto& sq = rq.EmplaceSquare(1, 0.0f, nullptr, kBlend, 0, mat);
  sq.destRect = {4.0f, 4.0f, 12.0f, 12.0f};
  sq.color = white;
  auto& l1 = rq.EmplaceLine(1, 0.0f, nullptr, kBlend, 0, mat);
  l1.start = {0.0f, 0.0f};
  l1.end = {20.0f, 20.0f};
  l1.thickness = 1.0f;
  l1.color = white;
  auto& l2 = rq.EmplaceLine(1, 0.0f, nullptr, kBlend, 0, mat);
  l2.start = {0.0f, 10.0f};
  l2.end = {20.0f, 30.0f};
  l2.thickness = 3.0f;
  l2.color = white;
  auto& t1 = rq.EmplaceTriangle(1, 0.0f, nullptr, kBlend, 0, mat);
  t1.p1 = {2.0f, 2.0f};
  t1.p2 = {10.0f, 2.0f};
  t1.p3 = {6.0f, 10.0f};
  t1.color = white;
  t1.filled = true;
  auto& t2 = rq.EmplaceTriangle(1, 0.0f, nullptr, kBlend, 0, mat);
  t2.p1 = {2.0f, 2.0f};
  t2.p2 = {10.0f, 2.0f};
  t2.p3 = {6.0f, 10.0f};
  t2.thickness = 1.0f;
  t2.color = white;
  t2.filled = false;
  auto& c1 = rq.EmplaceCircle(1, 0.0f, nullptr, kBlend, 0, mat);
  c1.center = {32.0f, 32.0f};
  c1.radiusX = 8.0f;
  c1.radiusY = 8.0f;
  c1.color = white;
  c1.filled = true;
  auto& c2 = rq.EmplaceCircle(1, 0.0f, nullptr, kBlend, 0, mat);
  c2.center = {32.0f, 32.0f};
  c2.radiusX = 8.0f;
  c2.radiusY = 8.0f;
  c2.thickness = 1.0f;
  c2.color = white;
  c2.filled = false;
  auto& p1 = rq.EmplaceCapsule(1, 0.0f, nullptr, kBlend, 0, mat);
  p1.start = {40.0f, 40.0f};
  p1.end = {52.0f, 48.0f};
  p1.radius = 4.0f;
  p1.color = white;
  p1.filled = true;
  auto& p2 = rq.EmplaceCapsule(1, 0.0f, nullptr, kBlend, 0, mat);
  p2.start = {40.0f, 40.0f};
  p2.end = {52.0f, 48.0f};
  p2.radius = 4.0f;
  p2.thickness = 1.0f;
  p2.color = white;
  p2.filled = false;
  rq.Sort();
  renderer.DrawQueue(rq, sdlRen);
  Check(true, "Renderer::DrawQueue rendered all untextured primitives with custom material cleanly");

  renderer.DestroyScene();
  matReg.DestroyAll();
  SDL_DestroyRenderer(sdlRen);
  SDL_DestroySurface(surf);
}

void TestReflectionNamedParamsAndReloadPreservation() {
  std::cout << "[MaterialRegistry: .shader.json reflection, SetParam*, and ReloadShader preservation]\n";
  const auto tempDir = std::filesystem::temp_directory_path() / "octarine_shader_refl_m3_test";
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  std::filesystem::create_directories(tempDir / "shaders", ec);

  auto write = [](const std::filesystem::path& p, const char* body) {
    std::ofstream out(p, std::ios::binary);
    out << body;
  };
  write(tempDir / "config.ini", "[Game]\nTitle=ReflTest\n");
  write(tempDir / "shaders" / "hit.frag.msl", "// msl v1");
  write(tempDir / "shaders" / "hit.shader.json", R"JSON({
    "schema_version": 1,
    "name": "hit",
    "stage": "fragment",
    "source": "shaders/hit.slang",
    "source_lang": "slang",
    "resources": { "num_samplers": 2, "num_uniform_buffers": 1 },
    "samplers": [
      { "name": "u_sprite_tex", "set": 2, "binding": 0, "role": "primary" },
      { "name": "u_lut", "set": 2, "binding": 1, "role": "extra", "extra_slot": 0 }
    ],
    "uniform_buffers": [{
      "name": "HitParams", "set": 3, "binding": 0, "size": 32,
      "fields": [
        { "name": "flash_color", "type": "vec4", "offset": 0, "size": 16 },
        { "name": "amount", "type": "float", "offset": 16, "size": 4 }
      ]
    }]
  })JSON");

  GameConfig cfg;
  cfg.LoadConfigFromFile(tempDir.string());
  AssetManager assets;
  assets.LoadGameConfig(cfg);
  MaterialRegistry reg(nullptr, &assets);
  const auto sh = reg.LoadShader("hit", "shaders/hit");
  Check(sh > 0, "LoadShader succeeds with .shader.json");
  const auto* refl = reg.GetShaderReflection(sh);
  Check(refl != nullptr && refl->numSamplers == 2 && refl->uniformBlockSize == 32,
        "ShaderReflection parsed numSamplers=2 and uniformBlockSize=32");

  const auto mat = reg.CreateMaterial(sh);
  std::uint32_t sz = 0;
  (void)reg.GetUniformBytes(mat, &sz);
  CheckEq(sz, 32U, "CreateMaterial pre-sizes uniform buffer from reflection");

  Check(reg.SetParamVec4(mat, "flash_color", 1.0f, 0.25f, 0.5f, 1.0f), "SetParamVec4 succeeds");
  Check(reg.SetParamFloat(mat, "amount", 0.75f), "SetParamFloat succeeds");
  Check(!reg.SetParamFloat(mat, "flash_color", 1.0f), "SetParamFloat rejects vec4 type mismatch");
  Check(!reg.SetParamFloat(mat, "nonexistent", 1.0f), "SetParamFloat rejects unknown param");
  Check(reg.SetParamTexture(mat, "u_lut", "lut_tex"), "SetParamTexture resolves extra sampler by name");
  Check(!reg.SetParamTexture(mat, "u_sprite_tex", "lut_tex"), "SetParamTexture rejects primary sampler");

  // Reload with swapped field offsets: amount moved to 0, flash_color moved to 16.
  write(tempDir / "shaders" / "hit.shader.json", R"JSON({
    "schema_version": 1,
    "name": "hit",
    "stage": "fragment",
    "source": "shaders/hit.slang",
    "source_lang": "slang",
    "resources": { "num_samplers": 2, "num_uniform_buffers": 1 },
    "uniform_buffers": [{
      "name": "HitParams", "set": 3, "binding": 0, "size": 32,
      "fields": [
        { "name": "amount", "type": "float", "offset": 0, "size": 4 },
        { "name": "flash_color", "type": "vec4", "offset": 16, "size": 16 }
      ]
    }]
  })JSON");
  Check(reg.ReloadShader(sh), "ReloadShader succeeds with updated .shader.json");
  const std::uint8_t* raw = reg.GetUniformBytes(mat, &sz);
  float vals[8]{};
  std::memcpy(vals, raw, sizeof(vals));
  Check(std::abs(vals[0] - 0.75f) < 1e-5f, "ReloadShader preserved 'amount' at new offset 0");
  Check(std::abs(vals[4] - 1.0f) < 1e-5f && std::abs(vals[5] - 0.25f) < 1e-5f,
        "ReloadShader preserved 'flash_color' at new offset 16");

  // Malformed .shader.json with wrongly typed fields must return false cleanly (no uncaught type_error).
  ShaderReflection badRefl{};
  std::string parseErr{};
  Check(!ParseShaderReflectionJson(R"({"schema_version":"1","name":123})", badRefl, &parseErr),
        "ParseShaderReflectionJson rejects string schema_version without throwing");
  Check(
      !ParseShaderReflectionJson(
          R"({"schema_version":1,"name":"x","resources":{"num_samplers":"two"},"samplers":[{"binding":null}],"uniform_buffers":[{"binding":0,"size":"bad","fields":[{"name":"a","type":"float","offset":"0","size":4}]}]})",
          badRefl, &parseErr),
      "ParseShaderReflectionJson rejects wrongly typed resource/field values without throwing");

  std::filesystem::remove_all(tempDir, ec);
}

void TestAllReflectionTypesAndMaterialRegistryEdgeCases() {
  std::cout << "[ShaderReflection & MaterialRegistry: all uniform types, backends, and edge cases]\n";
  ShaderReflection refl{};
  std::string err{};
  Check(!ParseShaderReflectionJson("{invalid json", refl, &err), "ParseShaderReflectionJson rejects invalid JSON");
  Check(!ParseShaderReflectionJson("[1, 2, 3]", refl, &err), "ParseShaderReflectionJson rejects JSON array");

  const char* fullJson = R"JSON({
    "schema_version": 1,
    "name": "all_types",
    "source": "shaders/all_types.slang",
    "source_lang": "slang",
    "resources": { "num_samplers": 2, "num_uniform_buffers": 1 },
    "samplers": [
      { "name": "u_sprite", "binding": 0, "role": "primary" },
      { "name": "u_noise", "binding": 1, "role": "extra", "extra_slot": 0 }
    ],
    "uniform_buffers": [{
      "binding": 0, "size": 192,
      "fields": [
        { "name": "f1", "type": "float", "offset": 0, "size": 4 },
        { "name": "i1", "type": "int", "offset": 4, "size": 4 },
        { "name": "v2", "type": "vec2", "offset": 8, "size": 8 },
        { "name": "v4", "type": "vec4", "offset": 16, "size": 16 },
        { "name": "iv2", "type": "ivec2", "offset": 32, "size": 8 },
        { "name": "u1", "type": "uint", "offset": 40, "size": 4 },
        { "name": "iv4", "type": "ivec4", "offset": 48, "size": 16 },
        { "name": "uv2", "type": "uvec2", "offset": 64, "size": 8 },
        { "name": "uv4", "type": "uvec4", "offset": 80, "size": 16 },
        { "name": "m4", "type": "mat4", "offset": 96, "size": 64 },
        { "name": "skip_unknown", "type": "mat3", "offset": 160, "size": 48 }
      ]
    }],
    "backends": {
      "msl": { "file": "all_types.frag.msl", "entrypoint": "main0", "override": true },
      "spv": { "file": "all_types.frag.spv", "entrypoint": "main", "override": false }
    }
  })JSON";
  Check(ParseShaderReflectionJson(fullJson, refl, &err), "ParseShaderReflectionJson parses all supported types");
  CheckEq(refl.fields.size(), static_cast<std::size_t>(10), "10 supported uniform types parsed, unknown skipped");
  Check(refl.FindBackend("msl") != nullptr && refl.FindBackend("msl")->isOverride, "FindBackend locates msl override");
  Check(refl.FindBackend("dxil") == nullptr, "FindBackend returns nullptr for missing backend");
  Check(std::string(ShaderUniformTypeName(ShaderUniformType::Vec2)) == "vec2", "ShaderUniformTypeName(Vec2)");
  Check(std::string(ShaderUniformTypeName(ShaderUniformType::Int)) == "int", "ShaderUniformTypeName(Int)");
  Check(std::string(ShaderUniformTypeName(ShaderUniformType::IVec2)) == "ivec2", "ShaderUniformTypeName(IVec2)");
  Check(std::string(ShaderUniformTypeName(ShaderUniformType::IVec4)) == "ivec4", "ShaderUniformTypeName(IVec4)");
  Check(std::string(ShaderUniformTypeName(ShaderUniformType::Uint)) == "uint", "ShaderUniformTypeName(Uint)");
  Check(std::string(ShaderUniformTypeName(ShaderUniformType::UVec2)) == "uvec2", "ShaderUniformTypeName(UVec2)");
  Check(std::string(ShaderUniformTypeName(ShaderUniformType::UVec4)) == "uvec4", "ShaderUniformTypeName(UVec4)");
  Check(std::string(ShaderUniformTypeName(ShaderUniformType::Mat4)) == "mat4", "ShaderUniformTypeName(Mat4)");
  Check(std::string(ShaderUniformTypeName(static_cast<ShaderUniformType>(99))) == "unknown",
        "ShaderUniformTypeName fallback");

  const auto tempDir = std::filesystem::temp_directory_path() / "octarine_matreg_edges_test";
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  std::filesystem::create_directories(tempDir / "shaders", ec);
  auto write = [](const std::filesystem::path& p, const char* body) {
    std::ofstream out(p, std::ios::binary);
    out << body;
  };
  write(tempDir / "config.ini", "[Game]\nTitle=Edges\n");
  write(tempDir / "shaders" / "all_types.frag.msl", "// msl");
  write(tempDir / "shaders" / "all_types.shader.json", fullJson);
  write(tempDir / "shaders" / "bad_meta.frag.msl", "// msl");
  write(tempDir / "shaders" / "bad_meta.shader.json", "{not valid json");

  GameConfig cfg;
  cfg.LoadConfigFromFile(tempDir.string());
  AssetManager assets;
  assets.LoadGameConfig(cfg);
  MaterialRegistry reg(nullptr, &assets);

  CheckEq(reg.LoadShader("", "shaders/all_types"), static_cast<MaterialRegistry::ShaderHandle>(0),
          "LoadShader rejects empty shaderId");
  Check(reg.LoadShader("missing_art", "shaders/does_not_exist") > 0, "fallback registers stub for missing artifact");
  const auto badSh = reg.LoadShader("bad_meta", "shaders/bad_meta.frag.msl");
  Check(badSh > 0 && reg.GetShaderReflection(badSh) == nullptr, "corrupt sidecar warns and leaves reflection empty");
  const auto badMat = reg.CreateMaterial(badSh);
  Check(!reg.SetParamFloat(badMat, "f1", 1.0f), "SetParamFloat fails cleanly without reflection");
  Check(!reg.SetParamTexture(badMat, "u_noise", "tex"), "SetParamTexture fails cleanly without reflection");

  // Reload bad_meta after fixing its sidecar to exercise nullopt -> reflection transition.
  write(tempDir / "shaders" / "bad_meta.shader.json", fullJson);
  Check(reg.ReloadShader(badSh), "ReloadShader transitions nullopt reflection to valid reflection");

  const auto sh = reg.LoadShader("all_types", "shaders/all_types.frag.msl");
  const auto mat = reg.CreateMaterial(sh);
  const std::array<float, 16> identity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  Check(reg.SetParamFloat(mat, "f1", 1.5f), "SetParamFloat");
  Check(reg.SetParamVec2(mat, "v2", 2.0f, 3.0f), "SetParamVec2");
  Check(reg.SetParamVec4(mat, "v4", 1.0f, 2.0f, 3.0f, 4.0f), "SetParamVec4");
  Check(reg.SetParamInt(mat, "i1", -42), "SetParamInt");
  Check(reg.SetParamIVec2(mat, "iv2", -1, 2), "SetParamIVec2");
  Check(reg.SetParamIVec4(mat, "iv4", -1, 2, -3, 4), "SetParamIVec4");
  Check(reg.SetParamUint(mat, "u1", 99U), "SetParamUint");
  Check(reg.SetParamUVec2(mat, "uv2", 10U, 20U), "SetParamUVec2");
  Check(reg.SetParamUVec4(mat, "uv4", 1U, 2U, 3U, 4U), "SetParamUVec4");
  Check(reg.SetParamMat4(mat, "m4", identity.data()), "SetParamMat4");

  std::uint32_t outSz = 123;
  Check(reg.GetUniformBytes(0, &outSz) == nullptr && outSz == 0U, "GetUniformBytes(0) zeroes outSize and returns null");
  CheckEq(reg.CloneMaterial(0), MaterialRegistry::kDefaultMaterialId, "CloneMaterial(0) returns 0");

  reg.SetPostProcessMaterial(mat);
  Check(reg.DestroyMaterial(mat), "DestroyMaterial clears post-process when destroying active post-process material");
  CheckEq(reg.GetPostProcessMaterial(), MaterialRegistry::kDefaultMaterialId, "post-process reset on DestroyMaterial");

  // Move constructor & move assignment.
  MaterialRegistry moved(std::move(reg));
  MaterialRegistry assigned;
  assigned = std::move(moved);
  Check(assigned.FindShader("all_types") == sh, "moved MaterialRegistry retains shaders");
  std::filesystem::remove_all(tempDir, ec);
}

void TestLuaMaterialsExtendedParamsAndGuards() {
  std::cout << "[Lua: materials.* lazy init, all param types, textures, and guard branches]\n";
  const auto tempDir = std::filesystem::temp_directory_path() / "octarine_lua_mat_ext_test";
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  std::filesystem::create_directories(tempDir / "shaders", ec);
  auto write = [](const std::filesystem::path& p, const char* body) {
    std::ofstream out(p, std::ios::binary);
    out << body;
  };
  write(tempDir / "config.ini", "[Game]\nTitle=LuaMatExt\n");
  write(tempDir / "shaders" / "ext.frag.msl", "// msl");
  write(tempDir / "shaders" / "ext.shader.json", R"JSON({
    "schema_version": 1, "name": "ext", "stage": "fragment",
    "resources": { "num_samplers": 2, "num_uniform_buffers": 1 },
    "samplers": [
      { "name": "u_sprite", "binding": 0, "role": "primary" },
      { "name": "u_lut", "binding": 1, "role": "extra", "extra_slot": 0 }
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
  })JSON");

  // Deliberately omit MaterialRegistry and RenderQueue initially to exercise EnsureMaterialRegistry & null-RQ guards.
  Game game;
  auto* reg = game.GetRegistry();
  GameConfig cfg;
  cfg.LoadConfigFromFile(tempDir.string());
  cfg.GetEngineOptions().headless = true;
  reg->Set<GameConfig>(cfg);
  auto& ectx = reg->Set<EngineContext>(EngineContext{});
  auto& assets = reg->Set<AssetManager>(AssetManager{});
  assets.LoadGameConfig(cfg);
  ectx.assets = &assets;
  sol::state& lua = game.GetLua();
  engine_bootstrap::InstallLuaLibraries(lua);
  RegisterAllLuaBindings();
  ScriptSystem scriptSystem;
  scriptSystem.CreateLuaBindings(lua);
  RegisterAllLuaModules(lua, game);

  const bool ok = RunLua(lua, R"LUA(
    sup_headless = materials.is_supported()
    no_rq_layer = materials.get_layer_material(0)
    materials.set_layer_material(-1, 1)
    neg_layer = materials.get_layer_material(-1)
    bad_sh = materials.load_shader("")
    sh = materials.load_shader("ext", "shaders/ext", { num_samplers = 2, num_uniform_buffers = 1, entrypoint = "main0" })
    mat = materials.create(sh, {
      textures = { u_lut = "lut_tex" },
      params = {
        f1 = 0.5, i1 = -7, u1 = 42,
        v2 = { 1.0, 2.0 }, v4 = { 1, 2, 3, 4 },
        iv2 = { -1, 2 }, iv4 = { -1, 2, -3, 4 },
        uv2 = { 5, 6 }, uv4 = { 1, 2, 3, 4 },
        m4 = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 }
      }
    })
    p_v2 = materials.set_param(mat, "v2", 3.0, 4.0)
    p_uv2 = materials.set_param(mat, "uv2", 7, 8)
    p_v4 = materials.set_param(mat, "v4", 0.1, 0.2, 0.3, 0.4)
    p_iv4 = materials.set_param(mat, "iv4", -10, 20, -30, 40)
    p_i1_oor = materials.set_param(mat, "i1", 1e20)
    p_u1_oor = materials.set_param(mat, "u1", -5)
    p_tex = materials.set_param_texture(mat, "u_lut", "lut_tex", "linear")
    p_tex_bad = materials.set_param_texture(0, "u_lut", "lut_tex")
    rel_handle = materials.reload_shader(sh)
    rel_bad = materials.reload_shader(false)
    u_slot1 = materials.set_uniform_vec4(mat, 1, 1, 2, 3, 4)
    u_bad = materials.set_uniform_float(0, 0, 1.0)
    tex_bad = materials.set_texture(0, 0, "x")
    clone_bad = materials.clone(0)
    destroy_bad = materials.destroy(0)
    blk_bad_id = materials.set_uniform_block(0, 1.0)
    blk_empty = materials.set_uniform_block(mat)
    blk_over = materials.set_uniform_block(mat,
      1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,
      1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,
      1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,
      1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16, 99)

    materials.set_world_post_process(mat, 90)
    wp_after_set = materials.get_world_post_process()
    materials.set_world_post_process(0)
    wp_after_clear = materials.get_world_post_process()

    materials.set_bloom({
      extract = mat,
      blur_h = mat,
      blur_v = mat,
      composite = mat,
      max_layer = 95,
      scale = 0.25,
      enabled = true
    })
    materials.set_bloom_enabled(false)
    materials.set_bloom_enabled(true)
    materials.set_bloom(nil)
  )LUA");
  Check(ok, "Lua extended materials script ran cleanly");
  CheckEq(lua["sup_headless"].get_or(true), false, "materials.is_supported() false when headless=true");
  CheckEq(lua["no_rq_layer"].get_or(-1), 0, "get_layer_material returns 0 without RenderQueue");
  CheckEq(lua["neg_layer"].get_or(-1), 0, "get_layer_material(-1) returns 0");
  CheckEq(lua["bad_sh"].get_or(-1), 0, "load_shader('') returns 0");
  CheckEq(lua["p_v2"].get_or(false), true, "set_param positional vec2");
  CheckEq(lua["p_uv2"].get_or(false), true, "set_param positional uvec2");
  CheckEq(lua["p_v4"].get_or(false), true, "set_param positional vec4");
  CheckEq(lua["p_iv4"].get_or(false), true, "set_param positional ivec4");
  CheckEq(lua["p_i1_oor"].get_or(true), false, "set_param rejects out-of-range int");
  CheckEq(lua["p_u1_oor"].get_or(true), false, "set_param rejects negative uint");
  CheckEq(lua["p_tex"].get_or(false), true, "set_param_texture succeeds");
  CheckEq(lua["p_tex_bad"].get_or(true), false, "set_param_texture rejects invalid id");
  CheckEq(lua["rel_handle"].get_or(false), true, "reload_shader by handle succeeds");
  CheckEq(lua["rel_bad"].get_or(true), false, "reload_shader rejects non-string/int");
  CheckEq(lua["u_slot1"].get_or(false), true, "set_uniform_vec4 slot 1 succeeds");
  CheckEq(lua["u_bad"].get_or(true), false, "set_uniform_float rejects id 0");
  CheckEq(lua["tex_bad"].get_or(true), false, "set_texture rejects id 0");
  CheckEq(lua["clone_bad"].get_or(-1), 0, "clone(0) returns 0");
  CheckEq(lua["destroy_bad"].get_or(true), false, "destroy(0) returns false");
  CheckEq(lua["blk_bad_id"].get_or(true), false, "set_uniform_block rejects id 0");
  CheckEq(lua["blk_empty"].get_or(true), false, "set_uniform_block rejects empty args");
  CheckEq(lua["blk_over"].get_or(false), true, "set_uniform_block caps >64 floats cleanly");
  CheckEq(lua["wp_after_set"].get_or(-1), lua["mat"].get_or(-2), "set_world_post_process / get_world_post_process");
  CheckEq(lua["wp_after_clear"].get_or(-1), 0, "set_world_post_process(0) clears world post-process");

  std::filesystem::remove_all(tempDir, ec);
}

int RunEngineCli(const std::vector<std::string>& args) {
  std::vector<const char*> cArgs;
  cArgs.reserve(args.size() + 1);
  for (const auto& a : args) cArgs.push_back(a.c_str());
  cArgs.push_back(nullptr);
  SDL_Process* proc = SDL_CreateProcess(cArgs.data(), false);
  if (proc == nullptr) return -1;
  int code = -1;
  SDL_WaitProcess(proc, true, &code);
  SDL_DestroyProcess(proc);
  return code;
}

std::string FindEngineBinary() {
  std::error_code ec;
  const char* base = SDL_GetBasePath();
  if (base == nullptr) return {};
  const std::filesystem::path dir(base);
  for (const char* name :
       {"OctarineEngine", "OctarineEngine.exe", "OctarineEngine-player", "OctarineEngine-player.exe"}) {
    if (std::filesystem::is_regular_file(dir / name, ec)) {
      return (dir / name).string();
    }
  }
  return {};
}

void TestRendererBackendOptionsAndMainCli() {
  std::cout << "[EngineOptions, GameConfig, Game, and Main CLI flag parsing]\n";
  Check(ParseRendererBackend("gpu") == RendererBackend::AutoGpu, "parse gpu");
  Check(ParseRendererBackend("auto") == RendererBackend::AutoGpu, "parse auto");
  Check(ParseRendererBackend("standard") == RendererBackend::Standard, "parse standard");
  Check(ParseRendererBackend("software") == RendererBackend::Software, "parse software");
  Check(!ParseRendererBackend("bogus").has_value(), "parse bogus returns nullopt");
  Check(RendererBackendToString(RendererBackend::AutoGpu) == "gpu", "toString AutoGpu");
  Check(RendererBackendToString(RendererBackend::Standard) == "standard", "toString Standard");
  Check(RendererBackendToString(RendererBackend::Software) == "software", "toString Software");
  Check(RendererBackendToString(static_cast<RendererBackend>(99)) == "gpu", "toString fallback");

  const auto tempDir = std::filesystem::temp_directory_path() / "octarine_main_cli_test";
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  std::filesystem::create_directories(tempDir, ec);
  {
    std::ofstream cfgOut(tempDir / "config.ini", std::ios::binary);
    cfgOut << "[Game]\nTitle=CliTest\nStartupScript=main.lua\nRendererBackend=software\n";
    std::ofstream luaOut(tempDir / "main.lua", std::ios::binary);
    luaOut << "function setup() end\n";
  }
  GameConfig cfg;
  Check(cfg.LoadConfigFromFile(tempDir.string()), "GameConfig loads RendererBackend=software");
  Check(cfg.GetEngineOptions().rendererBackend == RendererBackend::Software, "GameConfig::SetRendererBackend software");
  {
    std::ofstream cfgOut(tempDir / "config.ini", std::ios::binary);
    cfgOut << "[Game]\nTitle=CliTest\nStartupScript=main.lua\nRendererBackend=invalid_backend\n";
  }
  Check(cfg.LoadConfigFromFile(tempDir.string()), "GameConfig loads with unknown RendererBackend warning");
  Check(cfg.GetEngineOptions().rendererBackend == RendererBackend::Software,
        "GameConfig::SetRendererBackend ignores invalid");

  const std::string engineBin = FindEngineBinary();
  if (engineBin.empty()) {
    std::cout << "[Main CLI: SKIPPED (OctarineEngine binary not beside test)]\n";
    std::filesystem::remove_all(tempDir, ec);
    return;
  }

  CheckEq(RunEngineCli({engineBin, "--renderer"}), 1, "--renderer without value exits 1");
  CheckEq(RunEngineCli({engineBin, "--renderer=bogus"}), 1, "--renderer=bogus exits 1");
  CheckEq(RunEngineCli({engineBin, "-m"}), 1, "-m without value exits 1");
  CheckEq(RunEngineCli({engineBin, "--project-root"}), 1, "--project-root without value exits 1");
  CheckEq(RunEngineCli({engineBin, "--scripts-dir"}), 1, "--scripts-dir without value exits 1");
  CheckEq(RunEngineCli({engineBin, "--dev-listen"}), 1, "--dev-listen without value exits 1");
  CheckEq(RunEngineCli({engineBin, "--dev-listen", "notanint"}), 1, "--dev-listen non-integer exits 1");
  CheckEq(RunEngineCli({engineBin, "--dev-listen", "99999"}), 1, "--dev-listen out-of-range exits 1");

  const int rcBake =
      RunEngineCli({engineBin, "--renderer", "software", "--headless", "--quit-on-error", "--dev", "--use-manifest",
                    "--dev-listen", "8080", "--unknown-flag", "--scripts-dir", tempDir.string(), "--project-root",
                    tempDir.string(), tempDir.string(), "-m", "bake"});
  CheckEq(rcBake, 0, "OctarineEngine valid CLI flags + -m bake exits 0");

  const int rcBakeEq =
      RunEngineCli({engineBin, "--renderer=gpu", "--ui-preview-doc", "hud.oxml", "-m", "bake", tempDir.string()});
  CheckEq(rcBakeEq, 0, "OctarineEngine --renderer=gpu + --ui-preview-doc + -m bake exits 0");

  std::filesystem::remove_all(tempDir, ec);
}

void TestWorldPostBloomAndRawTextureHeadless() {
  std::cout << "[MaterialRegistry & Renderer: headless world post-process, bloom config, raw textures, post passes]\n";
  MaterialRegistry reg(nullptr, nullptr);
  const auto sh = reg.LoadShader("headless_fx", "shaders/headless_fx");
  const auto m1 = reg.CreateMaterial(sh);
  const auto m2 = reg.CreateMaterial(sh);
  const auto m3 = reg.CreateMaterial(sh);
  const auto m4 = reg.CreateMaterial(sh);
  Check(m1 != 0 && m2 != 0 && m3 != 0 && m4 != 0, "created 4 headless materials");

  reg.SetWorldPostProcess(m1, 88U);
  CheckEq(reg.GetWorldPostProcessMaterial(), m1, "GetWorldPostProcessMaterial returns m1");
  CheckEq(reg.GetWorldPostProcessMaxLayer(), 88U, "GetWorldPostProcessMaxLayer returns 88");
  Check(reg.DestroyMaterial(m1), "DestroyMaterial(m1) succeeds");
  CheckEq(reg.GetWorldPostProcessMaterial(), MaterialRegistry::kDefaultMaterialId,
          "destroying world post material resets world_post_material_id_");

  const auto m1b = reg.CreateMaterial(sh);
  alignas(64) char matTexA[64]{};
  alignas(64) char matTexB[64]{};
  auto* fakeTexA = reinterpret_cast<SDL_Texture*>(matTexA);
  auto* fakeTexB = reinterpret_cast<SDL_Texture*>(matTexB);

  Check(!reg.SetMaterialRawTexture(0, 0, fakeTexA), "SetMaterialRawTexture rejects id 0");
  Check(!reg.SetMaterialRawTexture(m4, MaterialRegistry::kMaxExtraSamplers, fakeTexA),
        "SetMaterialRawTexture rejects out-of-range slot");
  Check(reg.SetMaterialRawTexture(m4, 0U, fakeTexA, SDL_SCALEMODE_LINEAR), "SetMaterialRawTexture binds fakeTexA");
  Check(reg.SetMaterialRawTexture(m4, 0U, fakeTexA, SDL_SCALEMODE_LINEAR),
        "SetMaterialRawTexture idempotent repeat succeeds");
  Check(reg.SetMaterialRawTexture(m3, 1U, fakeTexB, SDL_SCALEMODE_NEAREST), "SetMaterialRawTexture binds fakeTexB");
  Check(!reg.ClearMaterialTexture(0, 0), "ClearMaterialTexture rejects id 0");
  Check(reg.ClearMaterialTexture(m3, 0U), "ClearMaterialTexture on empty slot is idempotent");
  Check(reg.ClearMaterialTexture(m3, 1U), "ClearMaterialTexture clears bound raw slot");
  Check(reg.SetMaterialRawTexture(m3, 0U, fakeTexB, SDL_SCALEMODE_LINEAR), "re-bind fakeTexB on m3");

  MaterialRegistry::BloomConfig cfg{m1b, m2, m3, m4, 97U, 0.5F, true};
  reg.SetBloomConfig(cfg);
  Check(reg.IsBloomConfigured(), "IsBloomConfigured true when all 4 materials valid and enabled");
  reg.SetBloomEnabled(false);
  Check(!reg.IsBloomConfigured(), "IsBloomConfigured false after SetBloomEnabled(false)");
  reg.SetBloomEnabled(true);
  Check(reg.IsBloomConfigured(), "IsBloomConfigured true after SetBloomEnabled(true)");

  // Switching compositeMat clears raw slot 0 on previous composite material.
  Check(reg.SetMaterialRawTexture(m4, 0U, fakeTexA, SDL_SCALEMODE_LINEAR), "bind raw tex on composite m4");
  cfg.compositeMat = m3;
  reg.SetBloomConfig(cfg);

  // InvalidateRawTexture clears matching textures across all active materials and ignores nullptr.
  reg.InvalidateRawTexture(nullptr);
  reg.InvalidateRawTexture(fakeTexB);
  Check(reg.DestroyMaterial(m2), "destroying bloom blurH material resets bloom_config_");
  Check(!reg.IsBloomConfigured(), "bloom_config_ cleared after destroying member material");

  // Exercise Renderer::RunPostScenePasses with MaterialRegistry attached on software renderer.
  if (SDL_Init(SDL_INIT_VIDEO)) {
    SDL_Surface* surf = SDL_CreateSurface(32, 32, SDL_PIXELFORMAT_RGBA8888);
    SDL_Renderer* swRen = (surf != nullptr) ? SDL_CreateSoftwareRenderer(surf) : nullptr;
    if (swRen != nullptr) {
      Renderer renderer;
      renderer.SetMaterialRegistry(&reg);
      Check(renderer.CreateScene(swRen, 32, 32), "software Renderer::CreateScene succeeds");
      int passCount = 0;
      renderer.AddPostScenePass([&](const Renderer::RenderPassContext&) { ++passCount; });
      RenderQueue rq(8);
      auto& sq = rq.EmplaceSquare(5U, 0.0f);
      sq.destRect = {0.0f, 0.0f, 8.0f, 8.0f};
      sq.color = {255, 0, 0, 255};
      rq.Sort();
      renderer.BeginScene(swRen);
      renderer.DrawQueue(rq, swRen);
      renderer.EndScene(swRen, false);
      CheckEq(passCount, 1, "Renderer::RunPostScenePasses invokes callback and resets material");
      renderer.DestroyScene();
      SDL_DestroyRenderer(swRen);
    }
    if (surf != nullptr) SDL_DestroySurface(surf);
  }
}

}  // namespace

OCTARINE_TEST_SUITE(GpuRenderStateTest) {
  Logger::Init();
  TestMaterialRegistryLifecycleAndSlotExhaustion();
  TestMaterialUniformUpdatesAndBounds();
  TestSoftwareFallbackAndBindResetSafety();
  TestRenderKeyMaterialSortingAndBatchingInvariants();
  TestLuaMaterialsAndSpriteMaterialBindings();
  TestLuaPrimitiveMaterialBindings();
  TestLiveGpuPrimitivesCustomMaterial();
  TestLiveGpuWorldPostSplitBloomAndRawTexture();
  TestAssetCatalogShaderExtensionsAndBareFallback();
  TestUntexturedPrimitivesWithCustomMaterialOnSoftware();
  TestReflectionNamedParamsAndReloadPreservation();
  TestAllReflectionTypesAndMaterialRegistryEdgeCases();
  TestLuaMaterialsExtendedParamsAndGuards();
  TestWorldPostBloomAndRawTextureHeadless();
  TestRendererBackendOptionsAndMainCli();
  return octarine::test::ReportSummary("OctarineGpuRenderStateTest");
}
