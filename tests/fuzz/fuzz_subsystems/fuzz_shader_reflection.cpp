#include <SDL3/SDL.h>
#include <fuzzer/FuzzedDataProvider.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sol/sol.hpp>
#include <string>
#include <string_view>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "AssetManager/AssetCatalog.h"
#include "AssetManager/AssetManager.h"
#include "AssetManager/SceneAssetScanner.h"
#include "Game/GameConfig.h"
#include "General/Logger.h"
#include "Renderer/MaterialPlan.h"
#include "Renderer/MaterialRegistry.h"
#include "Renderer/ShaderReflection.h"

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
    const auto path = base / ("octarine_fuzz_shader_refl_" + std::to_string(pid));
    std::filesystem::create_directories(path, ec);
    return path.string();
  }();
  return dir;
}

void WriteBytesFile(const std::filesystem::path& path, const char* data, std::size_t size) {
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (out && size > 0) {
    out.write(data, static_cast<std::streamsize>(size));
  }
}

void FuzzShaderReflectionJson(const uint8_t* data, std::size_t size) {
  const std::string_view jsonText(reinterpret_cast<const char*>(data), size);
  ShaderReflection refl{};
  std::string err{};
  if (!ParseShaderReflectionJson(jsonText, refl, &err)) {
    return;
  }

  for (const auto& field : refl.fields) {
    assert(!field.name.empty());
    assert(field.size > 0U);
    const ShaderUniformField* found = refl.FindField(field.name);
    assert(found != nullptr);
    const char* typeName = ShaderUniformTypeName(field.type);
    assert(typeName != nullptr && std::strcmp(typeName, "unknown") != 0);
  }

  for (const auto& sampler : refl.samplers) {
    if (!sampler.isPrimary) {
      const ShaderSamplerDesc* found = refl.FindExtraSampler(sampler.name);
      assert(found != nullptr);
      assert(!found->isPrimary);
    }
  }

  for (const auto& backend : refl.backends) {
    const ShaderBackendDesc* found = refl.FindBackend(backend.format);
    assert(found != nullptr);
  }

  assert(refl.FindField("__octarine_nonexistent_field__") == nullptr);
  assert(refl.FindExtraSampler("__octarine_nonexistent_sampler__") == nullptr);
  assert(refl.FindBackend("__octarine_nonexistent_backend__") == nullptr);

  // Exercise pure-CPU MaterialPlan validation, shader planning, uniform packing, and reload remapping
  // on every parsed ShaderReflection document.
  const ShaderReflectionValidation val = ValidateShaderReflection(refl);
  assert(MaterialPlanStatusName(val.status) != nullptr);

  ShaderCreatePlanInput createIn{};
  createIn.shaderId = refl.name.empty() ? std::string_view("fuzz_sh") : std::string_view(refl.name);
  createIn.requestedPath = refl.sourcePath;
  createIn.reflection = &refl;
  createIn.supportedFormats = MaterialShaderFormat::Msl | MaterialShaderFormat::Spirv;
  const ShaderCreatePlan createPlan = BuildShaderCreatePlan(createIn);
  (void)BuildShaderBinaryPlan(createPlan, size, MaterialShaderFormat::Msl, "", &refl);
  (void)BuildShaderBinaryPlan(createPlan, size, MaterialShaderFormat::Spirv, "", &refl);

  MaterialUniformBuffer ubuf{};
  ubuf.Reset(refl.uniformBlockSize);
  assert(ubuf.size <= kMaterialMaxUniformBytes && (ubuf.size % 16U) == 0U);
  std::array<std::uint8_t, 64> zeros{};
  for (const auto& field : refl.fields) {
    const std::uint32_t expectedSz = UniformTypeByteSize(field.type);
    if (expectedSz > 0U && expectedSz <= zeros.size()) {
      (void)ubuf.WriteReflected(&refl, field.name, field.type, zeros.data(), expectedSz);
    }
    const auto wrongType =
        (field.type == ShaderUniformType::Float) ? ShaderUniformType::Vec4 : ShaderUniformType::Float;
    (void)ubuf.WriteReflected(&refl, field.name, wrongType, zeros.data(), UniformTypeByteSize(wrongType));
  }
  ubuf.RemapAcrossReload(refl, refl);
  assert(ubuf.size <= kMaterialMaxUniformBytes && (ubuf.size % 16U) == 0U);

  std::array<MaterialSamplerSlotSpec, kMaterialMaxExtraSamplers> extraSamplers{};
  for (const auto& sampler : refl.samplers) {
    std::uint32_t slotIdx = 0U;
    if (ResolveExtraSamplerSlot(&refl, sampler.name, slotIdx) == MaterialPlanStatus::Ok) {
      assert(slotIdx < kMaterialMaxExtraSamplers);
      extraSamplers[slotIdx].textureAssetId = "fuzz_tex";
      extraSamplers[slotIdx].active = true;
    }
  }
  MaterialPlanInput planIn{};
  planIn.shaderId = createIn.shaderId;
  planIn.effectiveSamplers = refl.numSamplers;
  planIn.effectiveUniformBuffers = refl.numUniformBuffers;
  planIn.reflection = &refl;
  planIn.uniforms = &ubuf;
  planIn.extraSamplers = extraSamplers;
  const MaterialPlan matPlan = BuildMaterialPlan(planIn);
  if (matPlan.Ok()) {
    assert(matPlan.samplerBindingCount == matPlan.expectedExtraSamplers);
    assert(matPlan.samplerBindingCount <= kMaterialMaxExtraSamplers);
    assert(matPlan.uniformUploadSize <= kMaterialMaxUniformBytes);
    assert((matPlan.uniformUploadSize % 16U) == 0U);
  }
}

ShaderUniformType ConsumeUniformType(FuzzedDataProvider& fdp) {
  static constexpr std::array<ShaderUniformType, 10> kTypes = {
      ShaderUniformType::Float, ShaderUniformType::Vec2,  ShaderUniformType::Vec4, ShaderUniformType::Int,
      ShaderUniformType::IVec2, ShaderUniformType::IVec4, ShaderUniformType::Uint, ShaderUniformType::UVec2,
      ShaderUniformType::UVec4, ShaderUniformType::Mat4,
  };
  return kTypes[fdp.ConsumeIntegralInRange<std::size_t>(0, kTypes.size() - 1)];
}

MaterialShaderFormat ConsumeShaderFormat(FuzzedDataProvider& fdp) {
  static constexpr std::array<MaterialShaderFormat, 6> kFormats = {
      MaterialShaderFormat::Invalid, MaterialShaderFormat::Msl,  MaterialShaderFormat::Metallib,
      MaterialShaderFormat::Spirv,   MaterialShaderFormat::Dxil, MaterialShaderFormat::Wgsl,
  };
  return kFormats[fdp.ConsumeIntegralInRange<std::size_t>(0, kFormats.size() - 1)];
}

ShaderReflection BuildSyntheticReflection(FuzzedDataProvider& fdp) {
  ShaderReflection refl{};
  refl.name = fdp.ConsumeBool() ? "syn_fx" : fdp.ConsumeRandomLengthString(12);
  refl.sourcePath = fdp.ConsumeBool() ? "shaders/syn_fx.slang" : fdp.ConsumeRandomLengthString(20);
  refl.numSamplers = fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 8U);
  refl.numStorageTextures = fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 2U);
  refl.numStorageBuffers = fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 2U);
  refl.numUniformBuffers = fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 3U);

  const uint8_t blockKind = fdp.ConsumeIntegralInRange<uint8_t>(0, 4);
  if (blockKind == 0) {
    refl.uniformBlockSize = 0U;
  } else if (blockKind == 1) {
    refl.uniformBlockSize = fdp.ConsumeIntegralInRange<std::uint32_t>(1U, 16U) * 16U;
  } else if (blockKind == 2) {
    refl.uniformBlockSize = fdp.ConsumeIntegralInRange<std::uint32_t>(1U, 300U);
  } else {
    refl.uniformBlockSize = fdp.ConsumeIntegral<std::uint32_t>();
  }

  static constexpr std::array<const char*, 8> kFieldNames = {"f0", "v2", "v4", "i0", "u0", "m4", "tint", ""};
  const uint8_t fieldCount = fdp.ConsumeIntegralInRange<uint8_t>(0, 8);
  for (uint8_t i = 0; i < fieldCount && fdp.remaining_bytes() > 0; ++i) {
    ShaderUniformField f{};
    f.name = fdp.ConsumeBool() ? kFieldNames[fdp.ConsumeIntegralInRange<std::size_t>(0, kFieldNames.size() - 1)]
                               : fdp.ConsumeRandomLengthString(10);
    f.type = ConsumeUniformType(fdp);
    const uint8_t offKind = fdp.ConsumeIntegralInRange<uint8_t>(0, 4);
    if (offKind == 0) {
      f.offset = fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 15U) * 16U;
    } else if (offKind == 1) {
      f.offset = fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 64U) * 4U;
    } else if (offKind == 2) {
      f.offset = fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 260U);
    } else if (offKind == 3) {
      f.offset = 0xFFFFFFF0U;  // Adversarial uint32 wraparound offset
    } else {
      f.offset = fdp.ConsumeIntegral<std::uint32_t>();
    }
    f.size = fdp.ConsumeBool() ? UniformTypeByteSize(f.type) : fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 128U);
    refl.fields.push_back(std::move(f));
  }

  static constexpr std::array<const char*, 6> kSamplerNames = {"u_sprite", "u_lut", "u_noise", "u_mask", "u_bloom", ""};
  const uint8_t samplerCount = fdp.ConsumeIntegralInRange<uint8_t>(0, 6);
  for (uint8_t i = 0; i < samplerCount && fdp.remaining_bytes() > 0; ++i) {
    ShaderSamplerDesc s{};
    s.name = kSamplerNames[fdp.ConsumeIntegralInRange<std::size_t>(0, kSamplerNames.size() - 1)];
    s.binding = fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 6U);
    s.extraSlot = fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 6U);
    s.isPrimary = fdp.ConsumeBool();
    refl.samplers.push_back(std::move(s));
  }

  const uint8_t backendCount = fdp.ConsumeIntegralInRange<uint8_t>(0, 3);
  for (uint8_t i = 0; i < backendCount && fdp.remaining_bytes() > 0; ++i) {
    ShaderBackendDesc b{};
    b.format = std::string(MaterialShaderFormatKey(ConsumeShaderFormat(fdp)));
    b.file = fdp.ConsumeRandomLengthString(16);
    b.entrypoint = fdp.ConsumeRandomLengthString(12);
    b.isOverride = fdp.ConsumeBool();
    refl.backends.push_back(std::move(b));
  }
  return refl;
}

void FuzzMaterialPlanPureCpu(FuzzedDataProvider& fdp) {
  const ShaderReflection oldRefl = BuildSyntheticReflection(fdp);
  const ShaderReflection newRefl = BuildSyntheticReflection(fdp);

  const auto valOld = ValidateShaderReflection(oldRefl);
  const auto valNew = ValidateShaderReflection(newRefl);
  assert(MaterialPlanStatusName(valOld.status) != nullptr);
  assert(MaterialPlanStatusName(valNew.status) != nullptr);
  assert(MaterialPlanStatusName(static_cast<MaterialPlanStatus>(255)) != nullptr);
  (void)RoundUpUniformSize16(fdp.ConsumeIntegral<std::uint32_t>());
  (void)RoundUpUniformSize16(0xFFFFFFF5U);
  (void)UniformTypeByteSize(static_cast<ShaderUniformType>(99));
  (void)UniformTypeStd140Alignment(static_cast<ShaderUniformType>(99));

  ShaderCreatePlanInput createIn{};
  const std::string shaderId = fdp.ConsumeBool() ? oldRefl.name : fdp.ConsumeRandomLengthString(16);
  const std::string reqPath = fdp.ConsumeRandomLengthString(28);
  const std::string epOverride = fdp.ConsumeRandomLengthString(12);
  createIn.shaderId = shaderId;
  createIn.requestedPath = reqPath;
  if (fdp.ConsumeBool()) createIn.numSamplersOverride = fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 8U);
  if (fdp.ConsumeBool()) createIn.numUniformBuffersOverride = fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 3U);
  createIn.entrypointOverride = epOverride;
  createIn.reflection = fdp.ConsumeBool() ? &oldRefl : nullptr;
  createIn.supportedFormats = static_cast<MaterialShaderFormat>(fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 31U));

  const ShaderCreatePlan createPlan = BuildShaderCreatePlan(createIn);
  assert(MaterialPlanStatusName(createPlan.status) != nullptr);
  const MaterialShaderFormat binFmt = ConsumeShaderFormat(fdp);
  const ShaderBinaryPlan binPlan = BuildShaderBinaryPlan(createPlan, fdp.ConsumeIntegralInRange<std::size_t>(0U, 4096U),
                                                         binFmt, epOverride, createIn.reflection);
  assert(MaterialPlanStatusName(binPlan.status) != nullptr);
  if (binPlan.Ok()) {
    assert(binPlan.codeSize > 0U);
    assert(binPlan.format != MaterialShaderFormat::Invalid);
    assert(!binPlan.entrypoint.empty());
  }

  MaterialUniformBuffer ubuf{};
  ubuf.Reset(oldRefl.uniformBlockSize);
  assert(ubuf.size <= kMaterialMaxUniformBytes && (ubuf.size % 16U) == 0U);
  (void)ubuf.WriteFloat(fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 260U), fdp.ConsumeFloatingPoint<float>());
  (void)ubuf.WriteVec2(fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 260U), fdp.ConsumeFloatingPoint<float>(),
                       fdp.ConsumeFloatingPoint<float>());
  (void)ubuf.WriteVec4(fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 260U), fdp.ConsumeFloatingPoint<float>(),
                       fdp.ConsumeFloatingPoint<float>(), fdp.ConsumeFloatingPoint<float>(),
                       fdp.ConsumeFloatingPoint<float>());
  (void)ubuf.WriteBytes(0U, nullptr, 4U);

  std::array<MaterialSamplerSlotSpec, kMaterialMaxExtraSamplers> extraSamplers{};
  std::vector<MaterialPropertyEntry> entries;
  const uint8_t propCount = fdp.ConsumeIntegralInRange<uint8_t>(0, 12);
  entries.reserve(propCount);
  for (uint8_t i = 0; i < propCount && fdp.remaining_bytes() > 0; ++i) {
    MaterialPropertyEntry e{};
    e.kind = static_cast<MaterialPropertyKind>(fdp.ConsumeIntegralInRange<uint8_t>(0, 3));
    if (e.kind == MaterialPropertyKind::NamedUniform) {
      e.name = (!oldRefl.fields.empty() && fdp.ConsumeBool())
                   ? oldRefl.fields[fdp.ConsumeIntegralInRange<std::size_t>(0, oldRefl.fields.size() - 1)].name
                   : fdp.ConsumeRandomLengthString(10);
      e.uniformType = ConsumeUniformType(fdp);
      e.rawByteSize =
          fdp.ConsumeBool() ? UniformTypeByteSize(e.uniformType) : fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 72U);
      const auto bytes = fdp.ConsumeBytes<std::uint8_t>(std::min<std::size_t>(e.rawByteSize, e.rawBytes.size()));
      std::copy(bytes.begin(), bytes.end(), e.rawBytes.begin());
    } else if (e.kind == MaterialPropertyKind::RawUniform) {
      e.uniformType = ConsumeUniformType(fdp);
      e.byteOffset = fdp.ConsumeBool() ? (fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 64U) * 4U)
                                       : fdp.ConsumeIntegral<std::uint32_t>();
      e.rawByteSize =
          fdp.ConsumeBool() ? UniformTypeByteSize(e.uniformType) : fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 72U);
    } else if (e.kind == MaterialPropertyKind::NamedSampler) {
      e.name = (!oldRefl.samplers.empty() && fdp.ConsumeBool())
                   ? oldRefl.samplers[fdp.ConsumeIntegralInRange<std::size_t>(0, oldRefl.samplers.size() - 1)].name
                   : fdp.ConsumeRandomLengthString(10);
      e.textureAssetId = fdp.ConsumeBool() ? "tex_a" : fdp.ConsumeRandomLengthString(12);
      e.scaleMode = fdp.ConsumeBool() ? MaterialScaleMode::Linear : MaterialScaleMode::Nearest;
      e.useRawTexture = fdp.ConsumeBool();
    } else {
      e.extraSlot = fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 6U);
      e.textureAssetId = fdp.ConsumeBool() ? "tex_b" : fdp.ConsumeRandomLengthString(12);
      e.scaleMode = fdp.ConsumeBool() ? MaterialScaleMode::Linear : MaterialScaleMode::Nearest;
      e.useRawTexture = fdp.ConsumeBool();
    }
    entries.push_back(std::move(e));
  }

  MaterialPlanInput baseIn{};
  baseIn.shaderId = shaderId;
  baseIn.effectiveSamplers = createPlan.numSamplers;
  baseIn.effectiveUniformBuffers = createPlan.numUniformBuffers;
  baseIn.reflection = createIn.reflection;
  baseIn.hasShaderBinary = fdp.ConsumeBool();
  const auto batchRes = ApplyMaterialPropertiesAndPlan(baseIn, entries, ubuf, extraSamplers);
  assert(batchRes.appliedCount + batchRes.rejectedCount == entries.size());
  assert(MaterialPlanStatusName(batchRes.firstErrorStatus) != nullptr);
  assert(MaterialPlanStatusName(batchRes.finalPlan.status) != nullptr);
  if (batchRes.finalPlan.Ok()) {
    assert(batchRes.finalPlan.samplerBindingCount == batchRes.finalPlan.expectedExtraSamplers);
    assert(batchRes.finalPlan.samplerBindingCount <= kMaterialMaxExtraSamplers);
    assert(batchRes.finalPlan.uniformUploadSize <= kMaterialMaxUniformBytes);
    assert((batchRes.finalPlan.uniformUploadSize % 16U) == 0U);
    for (std::uint32_t i = 0; i < batchRes.finalPlan.samplerBindingCount; ++i) {
      assert(batchRes.finalPlan.samplerBindings[i].extraSlot == i);
      assert(batchRes.finalPlan.samplerBindings[i].shaderBinding == i + 1U);
      assert(batchRes.finalPlan.samplerBindings[i].useRawTexture ||
             !batchRes.finalPlan.samplerBindings[i].textureAssetId.empty());
    }
  }

  // Exercise direct defensive checks in BuildMaterialPlan (empty-active sampler and oversized UBO).
  if (fdp.ConsumeBool()) {
    MaterialPlanInput edgeIn{};
    edgeIn.shaderId = "edge";
    edgeIn.effectiveSamplers = 2U;
    edgeIn.effectiveUniformBuffers = 1U;
    edgeIn.extraSamplers[0].active = true;
    edgeIn.extraSamplers[0].hasRawTexture = false;
    edgeIn.extraSamplers[0].textureAssetId.clear();
    const auto edgePlan = BuildMaterialPlan(edgeIn);
    assert(edgePlan.status == MaterialPlanStatus::MissingSamplerTexture);
    assert(MaterialPlanStatusName(edgePlan.status) != nullptr);

    MaterialUniformBuffer oversized{};
    oversized.size = static_cast<std::uint32_t>(kMaterialMaxUniformBytes) + 16U;
    edgeIn.extraSamplers[0].textureAssetId = "ok_tex";
    edgeIn.uniforms = &oversized;
    const auto ovPlan = BuildMaterialPlan(edgeIn);
    assert(ovPlan.status == MaterialPlanStatus::UniformBlockTooLarge);
    assert(MaterialPlanStatusName(ovPlan.status) != nullptr);
  }

  ubuf.RemapAcrossReload(oldRefl, newRefl);
  assert(ubuf.size <= kMaterialMaxUniformBytes && (ubuf.size % 16U) == 0U);
}

void FuzzMaterialRegistryHeadless(FuzzedDataProvider& fdp) {
  alignas(64) static char kFakeTexA[64];
  alignas(64) static char kFakeTexB[64];
  auto* rawTexA = reinterpret_cast<SDL_Texture*>(kFakeTexA);
  auto* rawTexB = reinterpret_cast<SDL_Texture*>(kFakeTexB);

  namespace fs = std::filesystem;
  const fs::path root = fs::path(TempDirPath()) / "mat_reg_fuzz";
  std::error_code ec;
  fs::create_directories(root / "shaders", ec);

  static const std::string kValidMetaV1 = R"({
    "schema_version": 1, "name": "fx", "source": "shaders/fx.slang",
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
  })";
  static const std::string kValidMetaV2 = R"({
    "schema_version": 1, "name": "fx", "source": "shaders/fx.slang",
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
  })";

  static const std::string kInvalidLayoutMeta = R"({
    "schema_version": 1, "name": "fx",
    "resources": { "num_samplers": 9, "num_uniform_buffers": 1 }
  })";

  const uint8_t metaKind = fdp.ConsumeIntegralInRange<uint8_t>(0, 2);
  const std::string meta1 =
      (metaKind == 0) ? kValidMetaV1 : ((metaKind == 1) ? kInvalidLayoutMeta : fdp.ConsumeRandomLengthString(384));
  WriteBytesFile(root / "shaders" / "fx.frag.msl", "// msl", 6);
  WriteBytesFile(root / "bare_fx.frag.msl", "// bare", 7);
  WriteBytesFile(root / "shaders" / "fx.shader.json", meta1.data(), meta1.size());

  GameConfig cfg;
  static constexpr const char kIni[] = "GameTitle=MatFuzz\nStartupScript=main.lua\nBaseWidth=320\nBaseHeight=180\n";
  if (SDL_IOStream* cfgIo = SDL_IOFromConstMem(kIni, sizeof(kIni) - 1)) {
    (void)cfg.LoadConfigFromStream(cfgIo, root.string());
  }
  AssetManager assets;
  assets.LoadGameConfig(cfg);

  MaterialRegistry reg(nullptr, fdp.ConsumeBool() ? &assets : nullptr);
  if (fdp.ConsumeBool()) {
    (void)reg.LoadShader("bare_fx", "");
    (void)reg.LoadShader("bare_fx", "");  // Duplicate shader id lookup.
  }
  ShaderLoadOptions opts{};
  opts.path = fdp.ConsumeBool() ? "shaders/fx" : fdp.ConsumeRandomLengthString(24);
  if (fdp.ConsumeBool()) opts.numSamplers = fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 7U);
  if (fdp.ConsumeBool()) opts.numUniformBuffers = fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 2U);
  (void)reg.PlanShaderLoad("fx", opts);
  const std::string shName = fdp.ConsumeBool() ? "fx" : fdp.ConsumeRandomLengthString(12);
  const auto sh = reg.LoadShader(shName, opts);
  if (sh == 0) return;

  (void)reg.GetShaderReflection(sh);
  (void)reg.GetShaderReflection(0);
  (void)reg.GetShaderWatchInfo(sh);
  (void)reg.GetShaderWatchInfo(0);
  (void)reg.GetShaderCount();
  (void)reg.CreateMaterial(static_cast<MaterialRegistry::ShaderHandle>(0));
  const auto mat = fdp.ConsumeBool() ? reg.CreateMaterial(sh) : reg.CreateMaterial(shName);
  if (mat == 0) return;
  (void)reg.GetMaterialReflection(mat);
  (void)reg.GetMaterialReflection(0);
  (void)reg.GetMaterialShader(mat);
  (void)reg.GetMaterialShader(0);
  (void)reg.PlanMaterial(0);
  (void)reg.CloneMaterial(0);
  (void)reg.DestroyMaterial(0);
  std::uint32_t zeroSz = 0U;
  (void)reg.GetUniformBytes(0, &zeroSz);
  (void)reg.SetMaterialTexture(mat, MaterialRegistry::kMaxExtraSamplers, "oob");
  const float rawBytesPayload[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  (void)reg.SetUniformBytes(mat, 0U, rawBytesPayload, sizeof(rawBytesPayload));

  const uint8_t ops = fdp.ConsumeIntegralInRange<uint8_t>(1, 16);
  for (uint8_t i = 0; i < ops && fdp.remaining_bytes() > 0; ++i) {
    const uint8_t op = fdp.ConsumeIntegralInRange<uint8_t>(0, 17);
    switch (op) {
      case 0:
        (void)reg.SetUniformFloat(mat, fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 260U),
                                  fdp.ConsumeFloatingPoint<float>());
        break;
      case 1:
        (void)reg.SetUniformVec2(mat, fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 260U),
                                 fdp.ConsumeFloatingPoint<float>(), fdp.ConsumeFloatingPoint<float>());
        break;
      case 2:
        (void)reg.SetUniformVec4(mat, fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 260U),
                                 fdp.ConsumeFloatingPoint<float>(), fdp.ConsumeFloatingPoint<float>(),
                                 fdp.ConsumeFloatingPoint<float>(), fdp.ConsumeFloatingPoint<float>());
        break;
      case 3:
        (void)reg.SetParamFloat(mat, fdp.ConsumeBool() ? "f1" : fdp.ConsumeRandomLengthString(8),
                                fdp.ConsumeFloatingPoint<float>());
        break;
      case 4:
        (void)reg.SetParamVec2(mat, "v2", fdp.ConsumeFloatingPoint<float>(), fdp.ConsumeFloatingPoint<float>());
        break;
      case 5:
        (void)reg.SetParamVec4(mat, "v4", fdp.ConsumeFloatingPoint<float>(), fdp.ConsumeFloatingPoint<float>(),
                               fdp.ConsumeFloatingPoint<float>(), fdp.ConsumeFloatingPoint<float>());
        break;
      case 6:
        (void)reg.SetParamInt(mat, "i1", fdp.ConsumeIntegral<std::int32_t>());
        break;
      case 7:
        (void)reg.SetParamIVec2(mat, "iv2", fdp.ConsumeIntegral<std::int32_t>(), fdp.ConsumeIntegral<std::int32_t>());
        break;
      case 8:
        (void)reg.SetParamIVec4(mat, "iv4", fdp.ConsumeIntegral<std::int32_t>(), fdp.ConsumeIntegral<std::int32_t>(),
                                fdp.ConsumeIntegral<std::int32_t>(), fdp.ConsumeIntegral<std::int32_t>());
        break;
      case 9:
        (void)reg.SetParamUint(mat, "u1", fdp.ConsumeIntegral<std::uint32_t>());
        break;
      case 10:
        (void)reg.SetParamUVec2(mat, "uv2", fdp.ConsumeIntegral<std::uint32_t>(), fdp.ConsumeIntegral<std::uint32_t>());
        break;
      case 11:
        (void)reg.SetParamUVec4(mat, "uv4", fdp.ConsumeIntegral<std::uint32_t>(), fdp.ConsumeIntegral<std::uint32_t>(),
                                fdp.ConsumeIntegral<std::uint32_t>(), fdp.ConsumeIntegral<std::uint32_t>());
        break;
      case 12: {
        std::array<float, 16> m{};
        for (float& v : m) v = fdp.ConsumeFloatingPoint<float>();
        (void)reg.SetParamMat4(mat, "m4", m.data());
        break;
      }
      case 13:
        (void)reg.SetParamTexture(mat, fdp.ConsumeBool() ? "u_lut" : "u_noise",
                                  fdp.ConsumeBool() ? "tex_lut" : fdp.ConsumeRandomLengthString(10),
                                  fdp.ConsumeBool() ? SDL_SCALEMODE_LINEAR : SDL_SCALEMODE_NEAREST);
        break;
      case 14:
        (void)reg.SetMaterialRawTexture(mat, fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 5U),
                                        fdp.ConsumeBool() ? rawTexA : (fdp.ConsumeBool() ? rawTexB : nullptr),
                                        fdp.ConsumeBool() ? SDL_SCALEMODE_LINEAR : SDL_SCALEMODE_NEAREST);
        break;
      case 15:
        (void)reg.ClearMaterialTexture(mat, fdp.ConsumeIntegralInRange<std::uint32_t>(0U, 5U));
        break;
      case 16:
        reg.InvalidateRawTexture(fdp.ConsumeBool() ? rawTexA : rawTexB);
        break;
      default: {
        const std::string meta2 = fdp.ConsumeBool() ? kValidMetaV2 : fdp.ConsumeRandomLengthString(256);
        WriteBytesFile(root / "shaders" / "fx.shader.json", meta2.data(), meta2.size());
        if (fdp.ConsumeBool()) {
          (void)reg.ReloadShader(sh);
        } else {
          (void)reg.ReloadShader(shName);
        }
        break;
      }
    }
  }

  std::uint32_t uSize = 0U;
  (void)reg.GetUniformBytes(mat, &uSize);
  assert(uSize <= MaterialRegistry::kMaxUniformBytes && (uSize % 16U) == 0U);

  const MaterialPlan plan = reg.PlanMaterial(mat);
  if (plan.Ok()) {
    assert(plan.samplerBindingCount <= MaterialRegistry::kMaxExtraSamplers);
    assert(plan.uniformUploadSize <= MaterialRegistry::kMaxUniformBytes);
    assert((plan.uniformUploadSize % 16U) == 0U);
  }

  const auto cloneId = reg.CloneMaterial(mat);
  if (cloneId != 0) {
    (void)reg.PlanMaterial(cloneId);
    (void)reg.SetMaterialRawTexture(cloneId, 0U, rawTexA, SDL_SCALEMODE_LINEAR);
    reg.SetPostProcessMaterial(cloneId);
    reg.SetWorldPostProcess(mat, 90U);
    reg.SetBloomConfig(MaterialRegistry::BloomConfig{mat, cloneId, mat, cloneId, 90U, 0.5F, true});
    reg.SetBloomConfig(MaterialRegistry::BloomConfig{mat, cloneId, mat, mat, 90U, 0.5F, true});
    reg.SetBloomEnabled(false);
    reg.BindMaterial(nullptr, cloneId);
    reg.ResetMaterial(nullptr);
    MaterialRegistry moved(std::move(reg));
    (void)moved.DestroyMaterial(mat);
    (void)moved.DestroyMaterial(cloneId);
    moved.ClearMaterials();
  }
}

void FuzzMaterialPlanAndRegistry(const uint8_t* data, std::size_t size) {
  if (size < 2) return;
  FuzzedDataProvider fdp(data, size);
  if (fdp.ConsumeBool()) {
    FuzzMaterialPlanPureCpu(fdp);
  } else {
    FuzzMaterialRegistryHeadless(fdp);
  }
}

void FuzzAssetCatalogManifest(const uint8_t* data, std::size_t size) {
  if (size == 0) return;

  sol::state lua;
  ConfigureSandboxedLua(lua);

  SDL_IOStream* io = SDL_IOFromConstMem(data, size);
  if (io == nullptr) return;

  const std::string baseDir = TempDirPath();
  AssetCatalog catalog;
  const bool loaded = catalog.LoadManifestFromStream(io, lua, baseDir, "fuzz_manifest.lua");
  (void)loaded;

  if (catalog.Size() == 0) return;

  const std::size_t initialCount = catalog.Size();
  for (const auto& [id, entry] : catalog.Entries()) {
    assert(catalog.Contains(id));
    assert(catalog.Find(id) != nullptr);
    (void)toAssetTypeString(entry.type);
  }

  const uint8_t opFlags = data[0];
  if ((opFlags & 0x01U) != 0U) {
    catalog.UpdateDefaultScaleMode((opFlags & 0x02U) != 0U ? ScaleMode::Linear : ScaleMode::Nearest);
  }
  if ((opFlags & 0x04U) != 0U) {
    const std::vector<std::string> allowed = {"spv", ".msl", ""};
    const std::size_t removed = catalog.FilterShaderTargets(allowed);
    assert(removed <= initialCount);
    assert(catalog.Size() == initialCount - removed);
  }
  if ((opFlags & 0x10U) != 0U) {
    catalog.InstallLuaIdTable(lua, "fuzz_assets");
  }
  if ((opFlags & 0x08U) != 0U && catalog.Size() <= 32) {
    const std::string manifestOut = baseDir + "/out_manifest.lua";
    if (catalog.WriteManifest(manifestOut, baseDir)) {
      sol::state lua2;
      ConfigureSandboxedLua(lua2);
      AssetCatalog roundTrip;
      const bool ok2 = roundTrip.LoadManifest(manifestOut, lua2, baseDir);
      assert(ok2);
      assert(roundTrip.Size() == catalog.Size());
    }
  }
}

void FuzzAssetCatalogFilesystem(const uint8_t* data, std::size_t size) {
  if (size < 4) return;
  namespace fs = std::filesystem;
  const fs::path scanRoot = fs::path(TempDirPath()) / "scan_root";
  std::error_code ec;
  fs::create_directories(scanRoot / "images", ec);
  fs::create_directories(scanRoot / "fonts", ec);
  fs::create_directories(scanRoot / "audio", ec);
  fs::create_directories(scanRoot / "shaders", ec);
  fs::create_directories(scanRoot / "build", ec);  // skipped root dir

  // Ensure stub asset files exist (cheap no-op if already present).
  static bool initialized = false;
  if (!initialized) {
    WriteBytesFile(scanRoot / "images" / "hero.png", "PNG", 3);
    WriteBytesFile(scanRoot / "images" / "hero.atlas.png", "ATL", 3);  // ignored generated atlas
    WriteBytesFile(scanRoot / "fonts" / "ui.ttf", "TTF", 3);
    WriteBytesFile(scanRoot / "audio" / "hit.wav", "WAV", 3);
    WriteBytesFile(scanRoot / "shaders" / "fx.shader.json", "{}", 2);
    WriteBytesFile(scanRoot / "shaders" / "fx.spv", "SPV", 3);
    WriteBytesFile(scanRoot / "shaders" / "fx.override.msl", "MSL", 3);  // ignored override
    WriteBytesFile(scanRoot / "build" / "ignored.png", "IGN", 3);
    initialized = true;
  }

  // Write fuzzer-driven .meta sidecar to one of the assets.
  const uint8_t targetWhich = data[0] % 4U;
  const fs::path metaPaths[] = {
      scanRoot / "images" / "hero.png.meta",
      scanRoot / "fonts" / "ui.ttf.meta",
      scanRoot / "audio" / "hit.wav.meta",
      scanRoot / "shaders" / "fx.spv.meta",
  };
  for (std::size_t i = 0; i < 4; ++i) {
    if (i == targetWhich) {
      WriteBytesFile(metaPaths[i], reinterpret_cast<const char*>(data + 2), size - 2);
    } else {
      fs::remove(metaPaths[i], ec);
    }
  }

  sol::state lua;
  ConfigureSandboxedLua(lua);

  AssetCatalog catalog;
  std::vector<std::string> scanDirs;
  if ((data[1] & 0x01U) != 0U) {
    scanDirs = {"images", "fonts", "audio", "shaders", "../escape", "/abs/dir", "missing_dir", "images"};
  }
  const std::optional<ScaleMode> defMode =
      (data[1] & 0x02U) != 0U ? std::optional<ScaleMode>(ScaleMode::Linear) : std::nullopt;
  (void)catalog.ScanFilesystem(scanRoot.string(), lua, defMode, scanDirs);

  if ((data[1] & 0x04U) != 0U) {
    (void)catalog.Rescan(lua);
  }
  if ((data[1] & 0x08U) != 0U && size >= 18) {
    float fvals[4]{};
    std::memcpy(fvals, data + 2, sizeof(fvals));
    if (catalog.Contains("hero")) {
      catalog.SetAtlasMembership("hero", "__atlas_0", SDL_FRect{fvals[0], fvals[1], fvals[2], fvals[3]});
    }
    if (catalog.Contains("hit")) {
      catalog.SetAudioReplayGain("hit", fvals[0]);
    }
  }
  if ((data[1] & 0x10U) != 0U) {
    CatalogEntry extra{};
    extra.type = AssetType::Font;
    extra.id = "fuzz_font";
    extra.fullPath = (scanRoot / "fonts" / "ui.ttf").string();
    if (size >= 6) {
      std::memcpy(&extra.fontSize, data + 2, sizeof(float));
    }
    catalog.InsertOrReplace(std::move(extra));
  }
  if ((data[1] & 0x20U) != 0U) {
    const std::string outManifest = TempDirPath() + "/fs_manifest.lua";
    (void)catalog.WriteManifest(outManifest, scanRoot.string());
  }
  if ((data[1] & 0x40U) != 0U) {
    catalog.InstallLuaIdTable(lua, "assets");
    (void)lua.safe_script("return assets.hero", sol::script_pass_on_error);
    (void)lua.safe_script("return assets.definitely_missing_id", sol::script_pass_on_error);
  }
}

void FuzzSceneAssetScanner(const uint8_t* data, std::size_t size) {
  if (size < 2) return;

  sol::state lua;
  ConfigureSandboxedLua(lua);

  const uint8_t subMode = data[0] % 3U;
  const uint8_t* payload = data + 1;
  const std::size_t payloadSize = size - 1;

  if (subMode == 2) {
    // Exercise LDtk JSON dependency extraction (ExtractLdtkDependencyPaths / CollectLdtkFileAndDeps)
    // with a live AssetManager attached in LUA_REGISTRYINDEX["octarine_assets"].
    namespace fs = std::filesystem;
    const fs::path ldtkRoot = fs::path(TempDirPath()) / "ldtk_proj";
    const fs::path ldtkFile = ldtkRoot / "maps" / "level.ldtk";
    WriteBytesFile(ldtkFile, reinterpret_cast<const char*>(payload), payloadSize);

    static constexpr const char kIni[] = "GameTitle=Fuzz\nStartupScript=main.lua\nBaseWidth=320\nBaseHeight=180\n";
    GameConfig cfg;
    if (SDL_IOStream* cfgIo = SDL_IOFromConstMem(kIni, sizeof(kIni) - 1)) {
      (void)cfg.LoadConfigFromStream(cfgIo, ldtkRoot.string());
    }
    AssetManager am;
    am.LoadGameConfig(cfg);
    CatalogEntry mapEntry{};
    mapEntry.type = AssetType::Tilemap;
    mapEntry.id = "level.ldtk";
    mapEntry.fullPath = ldtkFile.string();
    am.GetCatalog().InsertOrReplace(std::move(mapEntry));

    CatalogEntry tilesetEntry{};
    tilesetEntry.type = AssetType::Texture;
    tilesetEntry.id = "tiles";
    tilesetEntry.fullPath = (ldtkRoot / "maps" / "tiles.png").string();
    am.GetCatalog().InsertOrReplace(std::move(tilesetEntry));

    lua_pushlightuserdata(lua.lua_state(), &am);
    lua_setfield(lua.lua_state(), LUA_REGISTRYINDEX, "octarine_assets");

    sol::table sceneTable = lua.create_table();
    if ((data[0] & 0x04U) != 0U) {
      sceneTable["tilemap"] = "maps/level.ldtk";
    } else {
      sol::table tm = lua.create_table();
      tm["ldtk"] = "maps/level.ldtk";
      sceneTable["tilemap"] = tm;
    }

    const auto refs = SceneAssetScanner::CollectRefs(sceneTable);
    const auto ids = SceneAssetScanner::Collect(sceneTable);
    assert(ids.size() <= refs.size());
    for (const auto& r : refs) {
      assert(!r.id.empty());
    }
    return;
  }

  sol::table sceneTable;
  if (subMode == 0) {
    const std::string script(reinterpret_cast<const char*>(payload), payloadSize);
    sol::protected_function_result res = lua.safe_script(script, sol::script_pass_on_error);
    if (!res.valid() || res.return_count() < 1 || !res[0].is<sol::table>()) {
      return;
    }
    sceneTable = res[0].get<sol::table>();
  } else {
    sceneTable = lua.create_table();
    std::size_t pos = 0;
    auto nextByte = [&]() -> uint8_t { return pos < payloadSize ? payload[pos++] : 0U; };
    auto nextStr = [&](std::size_t maxLen) -> std::string {
      if (pos >= payloadSize) return {};
      const uint8_t raw = nextByte();
      const std::size_t len = std::min<std::size_t>(raw % (maxLen + 1), payloadSize - pos);
      std::string out(reinterpret_cast<const char*>(payload + pos), len);
      pos += len;
      return out;
    };

    const uint8_t flags = nextByte();
    if ((flags & 0x01U) != 0U) {
      sol::table preload = lua.create_table();
      const std::size_t n = nextByte() % 6;
      for (std::size_t i = 0; i < n; ++i) {
        preload[i + 1] = nextStr(16);
      }
      sceneTable["preload"] = preload;
    }

    if ((flags & 0x02U) != 0U) {
      sol::table tm = lua.create_table();
      tm["texture_asset_id"] = nextStr(16);
      tm["tilemap_asset_id"] = nextStr(16);
      tm["asset_id"] = nextStr(16);
      sol::table ts = lua.create_table();
      ts[1] = nextStr(12);
      tm["tileset_asset_ids"] = ts;
      sceneTable["tilemap"] = tm;
    } else if ((flags & 0x04U) != 0U) {
      sceneTable["tilemap"] = nextStr(20);
    }

    const std::size_t entityCount = nextByte() % 6;
    sol::table entities = lua.create_table();
    std::vector<sol::table> nodes;
    for (std::size_t i = 0; i < entityCount; ++i) {
      sol::table ent = lua.create_table();
      ent["name"] = nextStr(12);
      sol::table comps = lua.create_table();
      const uint8_t compMask = nextByte();
      if ((compMask & 0x01U) != 0U) {
        sol::table sprite = lua.create_table();
        sprite["texture_asset_id"] = nextStr(16);
        comps["sprite"] = sprite;
      }
      if ((compMask & 0x02U) != 0U) {
        sol::table text = lua.create_table();
        text["font_id"] = nextStr(16);
        comps["text_label"] = text;
      }
      if ((compMask & 0x04U) != 0U) {
        sol::table audio = lua.create_table();
        audio["clip_id"] = nextStr(16);
        comps["audio_source"] = audio;
      }
      ent["components"] = comps;
      entities[i + 1] = ent;
      nodes.push_back(ent);
    }
    if ((flags & 0x08U) != 0U && nodes.size() >= 2) {
      sol::table children = lua.create_table();
      children[1] = nodes[1];
      nodes[0]["entities"] = children;
    }
    if ((flags & 0x10U) != 0U && !nodes.empty()) {
      sol::table cycle = lua.create_table();
      cycle[1] = nodes[0];
      nodes.back()["entities"] = cycle;
    }
    sceneTable["entities"] = entities;
  }

  const auto refs = SceneAssetScanner::CollectRefs(sceneTable);
  const auto ids = SceneAssetScanner::Collect(sceneTable);
  assert(ids.size() <= refs.size());
  for (const auto& r : refs) {
    assert(!r.id.empty());
  }
}

}  // namespace

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/) {
  Logger::Init();
  Logger::SetLevel("off");
  Logger::SetStdoutLevel("off");
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, std::size_t size) {
  if (size == 0 || size > kMaxInputBytes) {
    return 0;
  }

  switch (data[0] % 5U) {
    case 0U:
      FuzzShaderReflectionJson(data + 1, size - 1);
      break;
    case 1U:
      FuzzAssetCatalogManifest(data + 1, size - 1);
      break;
    case 2U:
      FuzzSceneAssetScanner(data + 1, size - 1);
      break;
    case 3U:
      FuzzAssetCatalogFilesystem(data + 1, size - 1);
      break;
    case 4U:
      FuzzMaterialPlanAndRegistry(data + 1, size - 1);
      break;
  }
  return 0;
}
