// Deterministic unit and fuzz regression tests for pure-CPU MaterialPlan
// and MaterialRegistry headless/GPU planning parity.

#include <SDL3/SDL.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "AssetManager/AssetManager.h"
#include "ECS/Registry.h"
#include "Engine/EngineBootstrap.h"
#include "Game/EngineContext.h"
#include "Game/Game.h"
#include "Game/GameConfig.h"
#include "General/Logger.h"
#include "Lua/Bindings/RegisterAllBindings.h"
#include "Lua/Modules/RegisterAllModules.h"
#include "Renderer/MaterialPlan.h"
#include "Renderer/MaterialRegistry.h"
#include "Renderer/ShaderReflection.h"
#include "Systems/ScriptSystem.h"
#include "Systems/TilemapSystem.h"
#include "TestHarness.h"

namespace {

using octarine::test::Check;
using octarine::test::CheckEq;

void TestUniformRemapUint32OverflowNoOob() {
  // Regression: RemapUniformBufferFields previously checked `offset + size <= kMaxUniformBytes`
  // using 32-bit unsigned addition, which wrapped to 0 for offset=0xFFFFFFF0, size=16 and
  // triggered an out-of-bounds memcpy read/write.
  ShaderReflection oldRefl{};
  oldRefl.uniformBlockSize = 32U;
  oldRefl.fields.push_back(ShaderUniformField{"bad_old", 0xFFFFFFF0U, 16U, ShaderUniformType::Vec4});
  oldRefl.fields.push_back(ShaderUniformField{"good_f", 0U, 4U, ShaderUniformType::Float});

  ShaderReflection newRefl{};
  newRefl.uniformBlockSize = 32U;
  newRefl.fields.push_back(ShaderUniformField{"bad_old", 0U, 16U, ShaderUniformType::Vec4});
  newRefl.fields.push_back(ShaderUniformField{"good_f", 16U, 4U, ShaderUniformType::Float});

  MaterialUniformBuffer buf{};
  buf.Reset(32U);
  Check(buf.WriteFloat(0U, 3.25f), "WriteFloat writes good_f at offset 0");
  buf.RemapAcrossReload(oldRefl, newRefl);

  float remapped = 0.0f;
  std::memcpy(&remapped, buf.data.data() + 16U, sizeof(remapped));
  Check(std::abs(remapped - 3.25f) < 1e-5f, "RemapAcrossReload preserved valid field while skipping overflow field");
  CheckEq(buf.size, 32U, "RemapAcrossReload kept 32-byte aligned block size");
  Check(!UniformRangeFits(0xFFFFFFF0U, 16U), "UniformRangeFits rejects uint32 wraparound");
  CheckEq(RoundUpUniformSize16(std::numeric_limits<std::uint32_t>::max()), 0xFFFFFFF0U,
          "RoundUpUniformSize16 saturates safely near UINT32_MAX without wrapping to 0");
}

void TestReflectionValidationRejectsMalformedLayouts() {
  // Duplicate extra sampler slot
  {
    ShaderReflection refl{};
    refl.numSamplers = 3U;
    refl.samplers.push_back(ShaderSamplerDesc{"u_primary", 0U, 0U, true});
    refl.samplers.push_back(ShaderSamplerDesc{"u_lut_a", 1U, 0U, false});
    refl.samplers.push_back(ShaderSamplerDesc{"u_lut_b", 2U, 0U, false});
    const auto v = ValidateShaderReflection(refl);
    Check(v.status == MaterialPlanStatus::DuplicateExtraSamplerSlot, "rejects duplicate extra sampler slot");
  }

  // Out-of-range extra sampler slot
  {
    ShaderReflection refl{};
    refl.numSamplers = 2U;
    refl.samplers.push_back(ShaderSamplerDesc{"u_lut", 5U, 4U, false});
    const auto v = ValidateShaderReflection(refl);
    Check(v.status == MaterialPlanStatus::OutOfRangeExtraSamplerSlot,
          "rejects extra slot >= kMaterialMaxExtraSamplers");
  }

  // Too many total samplers
  {
    ShaderReflection refl{};
    refl.numSamplers = 6U;
    const auto v = ValidateShaderReflection(refl);
    Check(v.status == MaterialPlanStatus::TooManySamplers, "rejects >5 total samplers");
  }

  // Misaligned std140 field
  {
    ShaderReflection refl{};
    refl.numSamplers = 1U;
    refl.uniformBlockSize = 16U;
    refl.fields.push_back(ShaderUniformField{"v2", 4U, 8U, ShaderUniformType::Vec2});
    const auto v = ValidateShaderReflection(refl);
    Check(v.status == MaterialPlanStatus::MisalignedUniformField, "rejects vec2 at offset 4");
  }

  // Overlapping uniform fields
  {
    ShaderReflection refl{};
    refl.numSamplers = 1U;
    refl.uniformBlockSize = 32U;
    refl.fields.push_back(ShaderUniformField{"a", 0U, 16U, ShaderUniformType::Vec4});
    refl.fields.push_back(ShaderUniformField{"b", 8U, 8U, ShaderUniformType::Vec2});
    const auto v = ValidateShaderReflection(refl);
    Check(v.status == MaterialPlanStatus::OverlappingUniformFields, "rejects overlapping uniform fields");
  }

  // Wrong field byte size for declared type
  {
    ShaderReflection refl{};
    refl.numSamplers = 1U;
    refl.uniformBlockSize = 16U;
    refl.fields.push_back(ShaderUniformField{"f", 0U, 8U, ShaderUniformType::Float});
    const auto v = ValidateShaderReflection(refl);
    Check(v.status == MaterialPlanStatus::InvalidUniformFieldSize, "rejects float field with size 8");
  }

  // Unaligned or oversized uniform block
  {
    ShaderReflection refl{};
    refl.uniformBlockSize = 20U;
    Check(ValidateShaderReflection(refl).status == MaterialPlanStatus::UniformBlockUnaligned,
          "rejects non-16-byte-multiple uniformBlockSize");
    refl.uniformBlockSize = 272U;
    Check(ValidateShaderReflection(refl).status == MaterialPlanStatus::UniformBlockTooLarge,
          "rejects >256B uniformBlockSize");
  }
}

void TestMaterialPlanSamplersUniformsAndRegistryParity() {
  MaterialRegistry reg(nullptr, nullptr);

  ShaderLoadOptions tooMany{};
  tooMany.path = "shaders/too_many";
  tooMany.numSamplers = 6U;
  CheckEq(reg.LoadShader("too_many", tooMany), static_cast<MaterialRegistry::ShaderHandle>(0),
          "LoadShader rejects >5 samplers via ShaderCreatePlan");

  ShaderLoadOptions opts{};
  opts.path = "shaders/multi_tex";
  opts.numSamplers = 3U;  // primary + 2 extra samplers (slots 0, 1)
  opts.numUniformBuffers = 1U;
  const auto sh = reg.LoadShader("multi_tex", opts);
  Check(sh != 0, "LoadShader accepts valid 3-sampler shader");

  const auto mat = reg.CreateMaterial(sh);
  Check(mat != 0, "CreateMaterial allocates slot");

  // Unbound extra samplers -> SamplerCountMismatch
  Check(reg.PlanMaterial(mat).status == MaterialPlanStatus::SamplerCountMismatch,
        "PlanMaterial detects missing extra sampler bindings");

  // Non-contiguous extra sampler (bind slot 1 without slot 0) -> NonContiguousExtraSampler
  Check(reg.SetMaterialTexture(mat, 1U, "tex_b", SDL_SCALEMODE_LINEAR), "bind slot 1");
  Check(reg.PlanMaterial(mat).status == MaterialPlanStatus::NonContiguousExtraSampler,
        "PlanMaterial detects hole at slot 0");

  // Bind slot 0 and write uniform -> Ok
  Check(reg.SetMaterialTexture(mat, 0U, "tex_a", SDL_SCALEMODE_NEAREST), "bind slot 0");
  Check(reg.SetUniformVec4(mat, 0U, 1.0f, 2.0f, 3.0f, 4.0f), "write vec4 uniform");
  const MaterialPlan plan = reg.PlanMaterial(mat);
  Check(plan.Ok(), "PlanMaterial succeeds once slots 0..1 are contiguously bound");
  CheckEq(plan.samplerBindingCount, 2U, "plan binds 2 extra samplers");
  CheckEq(plan.samplerBindings[0].shaderBinding, 1U, "extra slot 0 maps to shader binding 1");
  CheckEq(plan.samplerBindings[1].shaderBinding, 2U, "extra slot 1 maps to shader binding 2");
  Check(plan.samplerBindings[1].scaleMode == MaterialScaleMode::Linear, "slot 1 preserves Linear scale mode");
  CheckEq(plan.uniformUploadSize, 16U, "plan reports 16-byte uniform upload size");
  Check(plan.hasAssetSampler, "plan tracks hasAssetSampler");

  // CloneMaterial must preserve hasAssetSampler & produce identical plan
  const auto cloned = reg.CloneMaterial(mat);
  Check(cloned != 0, "CloneMaterial succeeds");
  const MaterialPlan clonePlan = reg.PlanMaterial(cloned);
  Check(clonePlan.Ok() && clonePlan.hasAssetSampler && clonePlan.samplerBindingCount == 2U,
        "CloneMaterial preserves asset sampler metadata and plan");

  // Move assignment must preserve worldPostProcess and bloomConfig
  reg.SetWorldPostProcess(mat, 77U);
  reg.SetBloomConfig(MaterialRegistry::BloomConfig{mat, mat, mat, cloned, 77U, 0.5F, true});
  MaterialRegistry moved;
  moved = std::move(reg);
  CheckEq(moved.GetWorldPostProcessMaterial(), mat, "move assignment preserves world_post_material_id_");
  CheckEq(moved.GetWorldPostProcessMaxLayer(), 77U, "move assignment preserves world_post_max_layer_");
  Check(moved.IsBloomConfigured(), "move assignment preserves bloom_config_");
}

void TestTilemapLoadDataHugeTileSizeNoOverflowUb() {
  // Regression for Stage 1 fuzz_lua_bindings UBSan hit (signed integer overflow in
  // TilemapSystem::GetChunkPixelWidth / GetChunkPixelHeight when tile_size == INT32_MAX).
  Game game;
  Registry* reg = game.GetRegistry();
  reg->Set<GameConfig>(GameConfig{});
  reg->Set<EngineContext>(EngineContext{});
  sol::state& lua = game.GetLua();
  engine_bootstrap::InstallLuaLibraries(lua);
  engine_bootstrap::InstallCoreSingletons(*reg, reg->Get<EngineContext>(), 320, 180, true, &lua);
  RegisterAllLuaBindings();
  ScriptSystem scriptSystem;
  scriptSystem.CreateLuaBindings(lua);
  RegisterAllLuaModules(lua, game);

  const auto res = lua.safe_script(R"LUA(
    local ok = tilemap.load_data({
      tile_size = 2147483647,
      chunk_grid_width = 8,
      chunk_grid_height = 8,
      templates = { { id = "c0" } }
    })
    assert(ok == true)
    tilemap.unload()
  )LUA",
                                   sol::script_pass_on_error);
  Check(res.valid(), "tilemap.load_data clamps huge tile_size without signed overflow UB");

  // Also test TilemapSystem directly with un-clamped TilemapData (defense in depth).
  octarine::tilemap::TilemapData rawData{};
  rawData.tileSize = std::numeric_limits<int32_t>::max();
  rawData.chunkGridWidth = 8;
  rawData.chunkGridHeight = 8;
  octarine::tilemap::ChunkTemplate tmpl{};
  tmpl.identifier = "direct";
  tmpl.gridWidth = 8;
  tmpl.gridHeight = 8;
  rawData.templates.push_back(std::move(tmpl));
  TilemapSystem directSys;
  Check(directSys.LoadFromData(*reg, std::move(rawData)), "TilemapSystem::LoadFromData handles INT32_MAX tileSize");
  CheckEq(directSys.GetChunkPixelWidth(), std::numeric_limits<int32_t>::max(),
          "GetChunkPixelWidth saturates to INT32_MAX without signed overflow UB");
  CheckEq(directSys.GetChunkPixelHeight(), std::numeric_limits<int32_t>::max(),
          "GetChunkPixelHeight saturates to INT32_MAX without signed overflow UB");
  directSys.Unload(*reg);
  reg->ValidateInvariants();
}

void TestMaterialPlanStatusNamesAndFormatHelpers() {
  const std::array<MaterialPlanStatus, 23> allStatuses = {
      MaterialPlanStatus::Ok,
      MaterialPlanStatus::InvalidShaderId,
      MaterialPlanStatus::InvalidShaderBinary,
      MaterialPlanStatus::TooManySamplers,
      MaterialPlanStatus::SamplerCountMismatch,
      MaterialPlanStatus::NonContiguousExtraSampler,
      MaterialPlanStatus::DuplicateExtraSamplerSlot,
      MaterialPlanStatus::OutOfRangeExtraSamplerSlot,
      MaterialPlanStatus::DuplicateSamplerName,
      MaterialPlanStatus::InvalidPrimarySampler,
      MaterialPlanStatus::UnknownSamplerName,
      MaterialPlanStatus::MissingSamplerTexture,
      MaterialPlanStatus::UniformBlockTooLarge,
      MaterialPlanStatus::UniformBlockUnaligned,
      MaterialPlanStatus::DuplicateUniformField,
      MaterialPlanStatus::InvalidUniformFieldSize,
      MaterialPlanStatus::MisalignedUniformField,
      MaterialPlanStatus::UniformFieldOutOfBounds,
      MaterialPlanStatus::OverlappingUniformFields,
      MaterialPlanStatus::MissingReflection,
      MaterialPlanStatus::UnknownUniformField,
      MaterialPlanStatus::UniformTypeMismatch,
      MaterialPlanStatus::InvalidUniformWrite,
  };
  for (const auto st : allStatuses) {
    Check(std::string_view(MaterialPlanStatusName(st)) != "unknown",
          "MaterialPlanStatusName returns canonical name for every valid enum");
  }
  CheckEq(std::string(MaterialPlanStatusName(static_cast<MaterialPlanStatus>(255))), std::string("unknown"),
          "MaterialPlanStatusName falls back to unknown for out-of-range status");

  const MaterialShaderFormat mask = MaterialShaderFormat::Msl | MaterialShaderFormat::Spirv;
  Check(HasShaderFormatFlag(mask, MaterialShaderFormat::Msl), "HasShaderFormatFlag matches MSL bit");
  Check((mask & MaterialShaderFormat::Spirv) == MaterialShaderFormat::Spirv, "operator& isolates SPIRV bit");
  CheckEq(std::string(MaterialShaderFormatKey(MaterialShaderFormat::Msl)), std::string("msl"), "msl format key");
  CheckEq(std::string(MaterialShaderFormatKey(MaterialShaderFormat::Metallib)), std::string("metallib"),
          "metallib format key");
  CheckEq(std::string(MaterialShaderFormatKey(MaterialShaderFormat::Spirv)), std::string("spv"), "spv format key");
  CheckEq(std::string(MaterialShaderFormatKey(MaterialShaderFormat::Dxil)), std::string("dxil"), "dxil format key");
  CheckEq(std::string(MaterialShaderFormatKey(MaterialShaderFormat::Wgsl)), std::string("wgsl"), "wgsl format key");
  CheckEq(std::string(MaterialShaderFormatKey(MaterialShaderFormat::Invalid)), std::string(""), "invalid format key");

  ShaderReflection refl{};
  refl.backends.push_back(ShaderBackendDesc{"spv", "custom.spv", "frag_spv", false});
  CheckEq(ResolveShaderEntrypoint("explicit_ep", &refl, MaterialShaderFormat::Msl), std::string("explicit_ep"),
          "ResolveShaderEntrypoint prefers explicit override");
  CheckEq(ResolveShaderEntrypoint("", &refl, MaterialShaderFormat::Spirv), std::string("frag_spv"),
          "ResolveShaderEntrypoint reads reflection backend entrypoint");
  CheckEq(ResolveShaderEntrypoint("", nullptr, MaterialShaderFormat::Msl), std::string("main0"),
          "ResolveShaderEntrypoint defaults MSL to main0");
  CheckEq(ResolveShaderEntrypoint("", nullptr, MaterialShaderFormat::Dxil), std::string("main"),
          "ResolveShaderEntrypoint defaults DXIL to main");

  ShaderCreatePlanInput createIn{};
  createIn.shaderId = "fx";
  createIn.supportedFormats = mask;
  const ShaderCreatePlan okCreate = BuildShaderCreatePlan(createIn);
  Check(okCreate.Ok(), "BuildShaderCreatePlan succeeds for valid shaderId");

  const ShaderBinaryPlan okBin = BuildShaderBinaryPlan(okCreate, 64U, MaterialShaderFormat::Spirv, "", &refl);
  Check(okBin.Ok() && okBin.entrypoint == "frag_spv" && okBin.codeSize == 64U,
        "BuildShaderBinaryPlan populates entrypoint and resource counts");
  Check(BuildShaderBinaryPlan(okCreate, 0U, MaterialShaderFormat::Spirv, "", &refl).status ==
            MaterialPlanStatus::InvalidShaderBinary,
        "BuildShaderBinaryPlan rejects zero-byte binary");

  ShaderCreatePlan badCreate{};
  badCreate.status = MaterialPlanStatus::InvalidShaderId;
  badCreate.error = "empty";
  Check(BuildShaderBinaryPlan(badCreate, 64U, MaterialShaderFormat::Spirv, "", nullptr).status ==
            MaterialPlanStatus::InvalidShaderId,
        "BuildShaderBinaryPlan propagates invalid create plan status");
}

void TestMaterialPlanValidationErrors() {
  // Duplicate sampler name, bad primary binding, extra binding 0, empty/duplicate/OOB uniform fields.
  ShaderReflection dupName{};
  dupName.numSamplers = 3U;
  dupName.samplers.push_back(ShaderSamplerDesc{"u_dup", 1U, 0U, false});
  dupName.samplers.push_back(ShaderSamplerDesc{"u_dup", 2U, 1U, false});
  Check(ValidateShaderReflection(dupName).status == MaterialPlanStatus::DuplicateSamplerName,
        "rejects duplicate sampler name");

  ShaderReflection badPrimary{};
  badPrimary.numSamplers = 1U;
  badPrimary.samplers.push_back(ShaderSamplerDesc{"u_prim", 1U, 0U, true});
  Check(ValidateShaderReflection(badPrimary).status == MaterialPlanStatus::InvalidPrimarySampler,
        "rejects primary sampler with non-zero binding");

  ShaderReflection extraZero{};
  extraZero.numSamplers = 2U;
  extraZero.samplers.push_back(ShaderSamplerDesc{"u_extra", 0U, 0U, false});
  Check(ValidateShaderReflection(extraZero).status == MaterialPlanStatus::InvalidPrimarySampler,
        "rejects extra sampler claiming binding 0");

  ShaderReflection emptyField{};
  emptyField.uniformBlockSize = 16U;
  emptyField.fields.push_back(ShaderUniformField{"", 0U, 4U, ShaderUniformType::Float});
  Check(ValidateShaderReflection(emptyField).status == MaterialPlanStatus::UnknownUniformField,
        "rejects empty uniform field name");

  ShaderReflection dupField{};
  dupField.uniformBlockSize = 16U;
  dupField.fields.push_back(ShaderUniformField{"u_a", 0U, 4U, ShaderUniformType::Float});
  dupField.fields.push_back(ShaderUniformField{"u_a", 4U, 4U, ShaderUniformType::Float});
  Check(ValidateShaderReflection(dupField).status == MaterialPlanStatus::DuplicateUniformField,
        "rejects duplicate uniform field name");

  ShaderReflection oobField{};
  oobField.uniformBlockSize = 16U;
  oobField.fields.push_back(ShaderUniformField{"u_big", 16U, 4U, ShaderUniformType::Float});
  Check(ValidateShaderReflection(oobField).status == MaterialPlanStatus::UniformFieldOutOfBounds,
        "rejects uniform field exceeding uniformBlockSize");

  ShaderCreatePlanInput badReflCreate{};
  badReflCreate.shaderId = "bad_refl";
  badReflCreate.reflection = &oobField;
  Check(BuildShaderCreatePlan(badReflCreate).status == MaterialPlanStatus::UniformFieldOutOfBounds,
        "BuildShaderCreatePlan rejects invalid reflection");

  // WriteReflected misalignment/OOB and ResolveExtraSamplerSlot out-of-range slot.
  ShaderReflection badRefl{};
  badRefl.fields.push_back(ShaderUniformField{"u_mis", 4U, 8U, ShaderUniformType::Vec2});
  badRefl.fields.push_back(ShaderUniformField{"u_oob", 256U, 16U, ShaderUniformType::Vec4});
  badRefl.samplers.push_back(ShaderSamplerDesc{"u_bad_slot", 5U, 4U, false});

  MaterialUniformBuffer ubuf{};
  std::string detail{};
  const std::array<float, 4> vals = {1.0f, 2.0f, 3.0f, 4.0f};
  Check(ubuf.WriteReflected(&badRefl, "u_mis", ShaderUniformType::Vec2, vals.data(), 8U, &detail) ==
            MaterialPlanStatus::MisalignedUniformField,
        "WriteReflected rejects misaligned field");
  Check(ubuf.WriteReflected(&badRefl, "u_oob", ShaderUniformType::Vec4, vals.data(), 16U, &detail) ==
            MaterialPlanStatus::UniformFieldOutOfBounds,
        "WriteReflected rejects out-of-bounds field");
  std::uint32_t resolvedSlot = 0U;
  Check(ResolveExtraSamplerSlot(&badRefl, "u_bad_slot", resolvedSlot, &detail) ==
            MaterialPlanStatus::OutOfRangeExtraSamplerSlot,
        "ResolveExtraSamplerSlot rejects slot >= 4");
}

std::vector<MaterialPropertyEntry> MakeSampleMaterialPropertyEntries() {
  const float gain = 2.5f;
  const std::array<float, 4> tint = {0.5f, 0.25f, 0.75f, 1.0f};
  std::vector<MaterialPropertyEntry> entries;

  MaterialPropertyEntry namedOk{};
  namedOk.kind = MaterialPropertyKind::NamedUniform;
  namedOk.name = "u_gain";
  namedOk.uniformType = ShaderUniformType::Float;
  namedOk.rawByteSize = 4U;
  std::memcpy(namedOk.rawBytes.data(), &gain, sizeof(gain));
  entries.push_back(namedOk);

  MaterialPropertyEntry namedBadSize{};
  namedBadSize.kind = MaterialPropertyKind::NamedUniform;
  namedBadSize.name = "u_gain";
  namedBadSize.rawByteSize = 0U;
  entries.push_back(namedBadSize);

  MaterialPropertyEntry rawOk{};
  rawOk.kind = MaterialPropertyKind::RawUniform;
  rawOk.uniformType = ShaderUniformType::Vec4;
  rawOk.byteOffset = 16U;
  rawOk.rawByteSize = 16U;
  std::memcpy(rawOk.rawBytes.data(), tint.data(), sizeof(tint));
  entries.push_back(rawOk);

  MaterialPropertyEntry rawBadSize = rawOk;
  rawBadSize.rawByteSize = 8U;
  entries.push_back(rawBadSize);

  MaterialPropertyEntry rawMisaligned = rawOk;
  rawMisaligned.byteOffset = 4U;
  entries.push_back(rawMisaligned);

  MaterialPropertyEntry rawOob = rawOk;
  rawOob.byteOffset = 256U;
  entries.push_back(rawOob);

  MaterialPropertyEntry namedSamplerOk{};
  namedSamplerOk.kind = MaterialPropertyKind::NamedSampler;
  namedSamplerOk.name = "u_lut";
  namedSamplerOk.textureAssetId = "lut_tex";
  namedSamplerOk.scaleMode = MaterialScaleMode::Linear;
  entries.push_back(namedSamplerOk);

  MaterialPropertyEntry namedSamplerBad{};
  namedSamplerBad.kind = MaterialPropertyKind::NamedSampler;
  namedSamplerBad.name = "u_missing";
  entries.push_back(namedSamplerBad);

  MaterialPropertyEntry indexedSamplerOk{};
  indexedSamplerOk.kind = MaterialPropertyKind::IndexedSampler;
  indexedSamplerOk.extraSlot = 1U;
  indexedSamplerOk.useRawTexture = true;
  entries.push_back(indexedSamplerOk);

  MaterialPropertyEntry indexedSamplerBad{};
  indexedSamplerBad.kind = MaterialPropertyKind::IndexedSampler;
  indexedSamplerBad.extraSlot = 4U;
  entries.push_back(indexedSamplerBad);
  return entries;
}

void TestMaterialPlanPropertyBatchAndErrorPaths() {
  ShaderReflection validRefl{};
  validRefl.numSamplers = 3U;
  validRefl.numUniformBuffers = 1U;
  validRefl.uniformBlockSize = 32U;
  validRefl.samplers.push_back(ShaderSamplerDesc{"u_prim", 0U, 0U, true});
  validRefl.samplers.push_back(ShaderSamplerDesc{"u_lut", 1U, 0U, false});
  validRefl.samplers.push_back(ShaderSamplerDesc{"u_noise", 2U, 1U, false});
  validRefl.fields.push_back(ShaderUniformField{"u_gain", 0U, 4U, ShaderUniformType::Float});
  validRefl.fields.push_back(ShaderUniformField{"u_tint", 16U, 16U, ShaderUniformType::Vec4});

  MaterialUniformBuffer uniforms{};
  uniforms.Reset(32U);
  std::array<MaterialSamplerSlotSpec, kMaterialMaxExtraSamplers> extraSamplers{};

  MaterialPlanInput baseIn{};
  baseIn.shaderId = "batch_fx";
  baseIn.effectiveSamplers = 3U;
  baseIn.effectiveUniformBuffers = 1U;
  baseIn.reflection = &validRefl;
  baseIn.hasShaderBinary = true;

  const auto batchRes =
      ApplyMaterialPropertiesAndPlan(baseIn, MakeSampleMaterialPropertyEntries(), uniforms, extraSamplers);
  CheckEq(batchRes.appliedCount, 4U, "ApplyMaterialPropertiesAndPlan applies 4 valid entries");
  CheckEq(batchRes.rejectedCount, 6U, "ApplyMaterialPropertiesAndPlan rejects 6 invalid entries");
  Check(batchRes.firstErrorStatus == MaterialPlanStatus::InvalidUniformFieldSize, "records first error status");
  Check(batchRes.finalPlan.Ok() && batchRes.finalPlan.samplerBindingCount == 2U, "final plan succeeds");

  MaterialPlanInput noBin = baseIn;
  noBin.hasShaderBinary = false;
  Check(BuildMaterialPlan(noBin).status == MaterialPlanStatus::InvalidShaderBinary, "rejects missing binary");

  MaterialPlanInput tooMany = baseIn;
  tooMany.effectiveSamplers = 6U;
  Check(BuildMaterialPlan(tooMany).status == MaterialPlanStatus::TooManySamplers, "rejects >5 samplers");

  ShaderReflection badReflForPlan{};
  badReflForPlan.uniformBlockSize = 20U;
  MaterialPlanInput badPlanRefl = baseIn;
  badPlanRefl.reflection = &badReflForPlan;
  Check(BuildMaterialPlan(badPlanRefl).status == MaterialPlanStatus::UniformBlockUnaligned,
        "BuildMaterialPlan propagates invalid reflection");

  MaterialPlanInput missingTex = baseIn;
  missingTex.extraSamplers = extraSamplers;
  missingTex.extraSamplers[0].textureAssetId.clear();
  missingTex.extraSamplers[0].hasRawTexture = false;
  missingTex.extraSamplers[0].active = true;
  Check(BuildMaterialPlan(missingTex).status == MaterialPlanStatus::MissingSamplerTexture,
        "BuildMaterialPlan rejects active sampler with neither assetId nor raw texture");

  MaterialUniformBuffer hugeBuf{};
  hugeBuf.size = 512U;
  MaterialPlanInput hugeUniformIn = baseIn;
  hugeUniformIn.extraSamplers = std::move(extraSamplers);
  hugeUniformIn.uniforms = &hugeBuf;
  Check(BuildMaterialPlan(hugeUniformIn).status == MaterialPlanStatus::UniformBlockTooLarge,
        "BuildMaterialPlan rejects uniform buffer > 256 bytes");
}

void TestReloadShaderPreservesPreviousOnCorruptSidecar() {
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path tempRoot = fs::temp_directory_path(ec) / "octarine_mat_reload_sidecar_test";
  fs::remove_all(tempRoot, ec);
  fs::create_directories(tempRoot / "shaders", ec);

  const fs::path metaPath = tempRoot / "shaders" / "sidecar_fx.shader.json";
  {
    std::ofstream out(metaPath);
    out << R"JSON({
      "schema_version": 1,
      "name": "sidecar_fx",
      "resources": { "num_samplers": 1, "num_uniform_buffers": 1 },
      "uniform_buffers": [
        { "binding": 0, "size": 16, "fields": [ { "name": "u_strength", "type": "float", "offset": 0, "size": 4 } ] }
      ]
    })JSON";
  }

  GameConfig cfg;
  static constexpr const char kIni[] = "GameTitle=SidecarTest\nStartupScript=main.lua\nBaseWidth=320\nBaseHeight=180\n";
  if (SDL_IOStream* cfgIo = SDL_IOFromConstMem(kIni, sizeof(kIni) - 1)) {
    static_cast<void>(cfg.LoadConfigFromStream(cfgIo, tempRoot.string()));
  }
  AssetManager assets;
  assets.LoadGameConfig(cfg);
  MaterialRegistry reg(nullptr, &assets);

  ShaderLoadOptions opts{};
  opts.path = "shaders/sidecar_fx";
  const auto sh = reg.LoadShader("sidecar_fx", opts);
  Check(sh != 0U, "LoadShader loads shader with valid reflection sidecar");
  const auto mat = reg.CreateMaterial(sh);
  Check(reg.SetParamFloat(mat, "u_strength", 0.75f), "SetParamFloat succeeds using loaded reflection");

  // Overwrite sidecar with corrupt JSON: ReloadShader must fail and preserve the previous reflection.
  {
    std::ofstream out(metaPath);
    out << "{ corrupt json";
  }
  Check(!reg.ReloadShader(sh), "ReloadShader rejects corrupt reflection sidecar");
  Check(reg.SetParamFloat(mat, "u_strength", 0.5f), "Previous valid reflection preserved after failed sidecar reload");

  fs::remove_all(tempRoot, ec);
}

void TestFusedBloomConfigAndScaleSanitization() {
  std::cout << "[MaterialRegistry: bloom scale sanitization and fused world-post state machine]\n";
  Check(std::abs(MaterialRegistry::SanitizeBloomScale(0.25F) - 0.25F) < 1e-6F, "SanitizeBloomScale keeps 0.25");
  Check(std::abs(MaterialRegistry::SanitizeBloomScale(0.125F) - 0.125F) < 1e-6F, "SanitizeBloomScale keeps 0.125");
  Check(std::abs(MaterialRegistry::SanitizeBloomScale(0.01F) - 0.125F) < 1e-6F,
        "SanitizeBloomScale clamps tiny positive scale to 0.125");
  Check(std::abs(MaterialRegistry::SanitizeBloomScale(-4.0F) - 0.125F) < 1e-6F,
        "SanitizeBloomScale clamps negative scale to 0.125");
  Check(std::abs(MaterialRegistry::SanitizeBloomScale(3.5F) - 1.0F) < 1e-6F,
        "SanitizeBloomScale clamps >1.0 scale to 1.0");
  Check(std::abs(MaterialRegistry::SanitizeBloomScale(std::numeric_limits<float>::quiet_NaN()) - 0.5F) < 1e-6F,
        "SanitizeBloomScale maps NaN to default 0.5");
  Check(std::abs(MaterialRegistry::SanitizeBloomScale(std::numeric_limits<float>::infinity()) - 0.5F) < 1e-6F,
        "SanitizeBloomScale maps +Inf to default 0.5");

  MaterialRegistry reg(nullptr, nullptr);
  ShaderLoadOptions opts{};
  opts.path = "shaders/fused_bloom_stub";
  opts.numSamplers = 2U;
  opts.numUniformBuffers = 0U;
  const auto sh = reg.LoadShader("fused_bloom_stub", opts);
  const auto mFilter = reg.CreateMaterial(sh);
  const auto mWorldA = reg.CreateMaterial(sh);
  const auto mWorldB = reg.CreateMaterial(sh);
  Check(mFilter != 0U && mWorldA != 0U && mWorldB != 0U, "Created materials for fused bloom state machine test");

  // Fused bloom configured before world_post: not fused/configured until world_post is set (since composite == 0).
  MaterialRegistry::BloomConfig cfg{mFilter, mFilter, mFilter, 0U, 97U, 0.25F, true, true, 99U};
  reg.SetBloomConfig(cfg);
  CheckEq(static_cast<unsigned int>(reg.GetBloomConfig().worldPostBloomSlot),
          static_cast<unsigned int>(MaterialRegistry::kMaxExtraSamplers - 1U),
          "SetBloomConfig clamps out-of-range worldPostBloomSlot to kMaxExtraSamplers - 1");
  Check(!reg.IsBloomFusedWithWorldPost(), "IsBloomFusedWithWorldPost false when world_post is 0");
  Check(!reg.IsBloomConfigured(), "IsBloomConfigured false when composite == 0 and world_post == 0");

  cfg.worldPostBloomSlot = 0U;
  reg.SetBloomConfig(cfg);
  reg.SetWorldPostProcess(mWorldA, 97U);
  Check(reg.IsBloomFusedWithWorldPost(), "IsBloomFusedWithWorldPost true once world_post is set");
  Check(reg.IsBloomConfigured(), "IsBloomConfigured true with composite == 0 once fused world_post is set");

  // Disabling bloom turns off IsBloomConfigured while keeping IsBloomFusedWithWorldPost true for black fallback.
  reg.SetBloomEnabled(false);
  Check(!reg.IsBloomConfigured(), "SetBloomEnabled(false) turns off IsBloomConfigured");
  Check(reg.IsBloomFusedWithWorldPost(), "IsBloomFusedWithWorldPost remains true for black fallback binding");

  // Bind raw texture on mWorldA slot 0, then switch world_post to mWorldB: mWorldA slot 0 must be cleared.
  alignas(64) char fakeTexBuf[64]{};
  auto* fakeTex = reinterpret_cast<SDL_Texture*>(fakeTexBuf);
  Check(reg.SetMaterialRawTexture(mWorldA, 0U, fakeTex, SDL_SCALEMODE_LINEAR), "Bound raw tex on mWorldA slot 0");
  Check(reg.PlanMaterial(mWorldA).Ok(), "mWorldA plan Ok while extra slot 0 bound");
  reg.SetWorldPostProcess(mWorldB, 97U);
  Check(reg.PlanMaterial(mWorldA).status == MaterialPlanStatus::SamplerCountMismatch,
        "Switching SetWorldPostProcess clears raw bloom slot on previous world-post material");

  // Transitioning from standalone bloom to fused bloom while keeping compositeMat non-zero clears compositeMat slot 0.
  const MaterialRegistry::BloomConfig standaloneCfg{mFilter, mFilter, mFilter, mFilter, 97U, 0.5F, true, false, 0U};
  reg.SetBloomConfig(standaloneCfg);
  Check(reg.SetMaterialRawTexture(mFilter, 0U, fakeTex, SDL_SCALEMODE_LINEAR), "Bound raw tex on compositeMat slot 0");
  Check(reg.PlanMaterial(mFilter).Ok(), "compositeMat plan Ok while standalone extra slot 0 bound");
  const MaterialRegistry::BloomConfig fusedWithCompCfg{mFilter, mFilter, mFilter, mFilter, 97U, 0.25F, true, true, 0U};
  reg.SetBloomConfig(fusedWithCompCfg);
  Check(reg.PlanMaterial(mFilter).status == MaterialPlanStatus::SamplerCountMismatch,
        "Transitioning standalone -> fused bloom clears stale raw bloom slot on compositeMat");

  // Move assignment preserves fuseWithWorldPost and worldPostBloomSlot.
  cfg.worldPostBloomSlot = 1U;
  cfg.enabled = true;
  reg.SetBloomConfig(cfg);
  MaterialRegistry moved;
  moved = std::move(reg);
  Check(moved.IsBloomFusedWithWorldPost(), "Move assignment preserves IsBloomFusedWithWorldPost");
  CheckEq(static_cast<unsigned int>(moved.GetBloomConfig().worldPostBloomSlot), 1U,
          "Move assignment preserves worldPostBloomSlot");
  Check(std::abs(moved.GetBloomConfig().resolutionScale - 0.25F) < 1e-6F,
        "Move assignment preserves 0.25 resolutionScale");
}

}  // namespace

OCTARINE_TEST_SUITE(MaterialPlanFuzzRegressionTest) {
  Logger::Init();
  TestUniformRemapUint32OverflowNoOob();
  TestReflectionValidationRejectsMalformedLayouts();
  TestMaterialPlanSamplersUniformsAndRegistryParity();
  TestTilemapLoadDataHugeTileSizeNoOverflowUb();
  TestMaterialPlanStatusNamesAndFormatHelpers();
  TestMaterialPlanValidationErrors();
  TestMaterialPlanPropertyBatchAndErrorPaths();
  TestReloadShaderPreservesPreviousOnCorruptSidecar();
  TestFusedBloomConfigAndScaleSanitization();
  return octarine::test::ReportSummary("OctarineMaterialPlanFuzzRegressionTest");
}
