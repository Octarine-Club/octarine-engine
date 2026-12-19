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
#include "Components/SpriteComponent.h"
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
#include "Systems/ScriptSystem.h"
#include "TestHarness.h"

using octarine::BlendMode;
using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

alignas(64) char g_matTexA[64];
alignas(64) char g_matTexB[64];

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
  auto* texA = reinterpret_cast<SDL_Texture*>(g_matTexA);
  auto* texB = reinterpret_cast<SDL_Texture*>(g_matTexB);

  // Precedence: layer > depthBand > materialId > type > blendMode > batchKey
  const std::uint64_t kLayer0Mat2 = RenderKey::ComputeSortKey(0, 0.0f, SPRITE, texA, 0, 2);
  const std::uint64_t kLayer1Mat0 = RenderKey::ComputeSortKey(1, 0.0f, SPRITE, texA, 0, 0);
  Check(kLayer1Mat0 > kLayer0Mat2, "layer outranks materialId");

  const std::uint64_t kBand0Mat5 = RenderKey::ComputeSortKey(0, 0.0f, SPRITE, texA, 0, 5);
  const std::uint64_t kBand1Mat1 = RenderKey::ComputeSortKey(0, 32.0f, SPRITE, texA, 0, 1);
  Check(kBand1Mat1 > kBand0Mat5, "depthBand outranks materialId");

  const std::uint64_t kMat1AddTexB =
      RenderKey::ComputeSortKey(0, 0.0f, TILE_CHUNK, texB, static_cast<std::uint8_t>(BlendMode::Add), 1);
  const std::uint64_t kMat2BlendTexA =
      RenderKey::ComputeSortKey(0, 0.0f, SPRITE, texA, static_cast<std::uint8_t>(BlendMode::Blend), 2);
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

}  // namespace

int main() {
  Logger::Init();
  TestMaterialRegistryLifecycleAndSlotExhaustion();
  TestMaterialUniformUpdatesAndBounds();
  TestSoftwareFallbackAndBindResetSafety();
  TestRenderKeyMaterialSortingAndBatchingInvariants();
  TestLuaMaterialsAndSpriteMaterialBindings();
  TestAssetCatalogShaderExtensionsAndBareFallback();
  TestUntexturedPrimitivesWithCustomMaterialOnSoftware();
  TestReflectionNamedParamsAndReloadPreservation();
  TestAllReflectionTypesAndMaterialRegistryEdgeCases();
  TestLuaMaterialsExtendedParamsAndGuards();
  TestRendererBackendOptionsAndMainCli();
  return octarine::test::ReportSummary("OctarineGpuRenderStateTest");
}
