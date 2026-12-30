#include "Lua/Modules/MaterialsModuleLuaBinding.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>

#include "AssetManager/AssetManager.h"
#include "ECS/Registry.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/LuaSafeNumbers.h"
#include "Lua/LuaSchemaRegistry.h"
#include "Renderer/MaterialRegistry.h"
#include "Renderer/RenderQueue.h"

namespace {
using octarine::lua_safe::ReadIntegralOr;
using octarine::lua_safe::ReadOptIntegral;
using octarine::lua_safe::SafeInt;
using octarine::lua_schema::LuaSchemaRegistry;

MaterialRegistry* EnsureMaterialRegistry(LuaBindingContext& ctx) {
  Registry* reg = ctx.GetRegistry();
  if (reg == nullptr) {
    return nullptr;
  }
  if (auto* existing = reg->TryGet<MaterialRegistry>()) {
    return existing;
  }
  auto* assets = reg->TryGet<AssetManager>();
  SDL_Renderer* renderer = ctx.GetRenderer();
  if (renderer == nullptr) {
    if (const auto* ectx = reg->TryGet<EngineContext>()) {
      renderer = ectx->sdlRenderer;
      if (assets == nullptr) {
        assets = ectx->assets;
      }
    }
  }
  auto& created = reg->Set<MaterialRegistry>(MaterialRegistry(renderer, assets));
  if (auto* ectx = reg->TryGet<EngineContext>()) {
    ectx->materials = &created;
  }
  return &created;
}

std::uint8_t ClampMaterialId(const int id) noexcept { return static_cast<std::uint8_t>(std::clamp(id, 0, 255)); }

std::uint32_t ResolveByteOffset(const int slotOrOffset) noexcept {
  if (slotOrOffset <= 0) {
    return 0u;
  }
  const auto u = static_cast<std::uint32_t>(slotOrOffset);
  if (u < 4u) {
    return u * 16u;
  }
  return u;
}

SDL_ScaleMode ParseScaleMode(const sol::optional<std::string>& modeOpt) noexcept {
  if (modeOpt.has_value() && (*modeOpt == "linear" || *modeOpt == "Linear" || *modeOpt == "LINEAR")) {
    return SDL_SCALEMODE_LINEAR;
  }
  return SDL_SCALEMODE_NEAREST;
}

void ApplyShaderOptionTable(const sol::table& t, ShaderLoadOptions& opts) {
  if (const auto p = t.get<sol::optional<std::string>>("path"); p.has_value() && !p->empty()) {
    opts.path = *p;
  }
  if (const auto s = ReadOptIntegral<std::uint32_t>(t, "samplers"); s.has_value()) {
    opts.numSamplers = std::max(1u, *s);
  } else if (const auto ns = ReadOptIntegral<std::uint32_t>(t, "num_samplers"); ns.has_value()) {
    opts.numSamplers = std::max(1u, *ns);
  }
  if (const auto u = ReadOptIntegral<std::uint32_t>(t, "uniform_buffers"); u.has_value()) {
    opts.numUniformBuffers = u;
  } else if (const auto nu = ReadOptIntegral<std::uint32_t>(t, "num_uniform_buffers"); nu.has_value()) {
    opts.numUniformBuffers = nu;
  }
  if (const auto ep = t.get<sol::optional<std::string>>("entrypoint"); ep.has_value()) {
    opts.entrypoint = *ep;
  }
}

ShaderLoadOptions ParseShaderLoadOptions(const std::string& /*shaderId*/, const sol::optional<sol::object>& pathOrOpts,
                                         const sol::optional<sol::table>& extraOpts) {
  ShaderLoadOptions opts;
  if (pathOrOpts.has_value()) {
    if (pathOrOpts->is<std::string>()) {
      opts.path = pathOrOpts->as<std::string>();
    } else if (pathOrOpts->is<sol::table>()) {
      ApplyShaderOptionTable(pathOrOpts->as<sol::table>(), opts);
    }
  }
  if (extraOpts.has_value()) {
    ApplyShaderOptionTable(*extraOpts, opts);
  }
  return opts;
}

bool TryDoubleToInt32(const double v, std::int32_t& out) noexcept {
  if (!std::isfinite(v) || v < static_cast<double>(std::numeric_limits<std::int32_t>::min()) ||
      v > static_cast<double>(std::numeric_limits<std::int32_t>::max())) {
    return false;
  }
  out = static_cast<std::int32_t>(v);
  return true;
}

bool TryDoubleToUint32(const double v, std::uint32_t& out) noexcept {
  if (!std::isfinite(v) || v < 0.0 || v > static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
    return false;
  }
  out = static_cast<std::uint32_t>(v);
  return true;
}

template <std::size_t N>
bool ReadIntTable(const sol::table& t, std::array<std::int32_t, N>& out) {
  for (std::size_t i = 0; i < N; ++i) {
    const double v = t.get_or(static_cast<int>(i + 1), 0.0);
    if (!TryDoubleToInt32(v, out[i])) return false;
  }
  return true;
}

template <std::size_t N>
bool ReadUintTable(const sol::table& t, std::array<std::uint32_t, N>& out) {
  for (std::size_t i = 0; i < N; ++i) {
    const double v = t.get_or(static_cast<int>(i + 1), 0.0);
    if (!TryDoubleToUint32(v, out[i])) return false;
  }
  return true;
}

bool DispatchSetParamTable(MaterialRegistry& matReg, const MaterialRegistry::MaterialId id, const std::string& name,
                           const ShaderUniformType type, const sol::table& t) {
  if (type == ShaderUniformType::Vec2) {
    return matReg.SetParamVec2(id, name, t.get_or(1, 0.0f), t.get_or(2, 0.0f));
  }
  if (type == ShaderUniformType::Vec4) {
    return matReg.SetParamVec4(id, name, t.get_or(1, 0.0f), t.get_or(2, 0.0f), t.get_or(3, 0.0f), t.get_or(4, 0.0f));
  }
  if (type == ShaderUniformType::IVec2) {
    std::array<std::int32_t, 2> v{};
    return ReadIntTable(t, v) && matReg.SetParamIVec2(id, name, v[0], v[1]);
  }
  if (type == ShaderUniformType::IVec4) {
    std::array<std::int32_t, 4> v{};
    return ReadIntTable(t, v) && matReg.SetParamIVec4(id, name, v[0], v[1], v[2], v[3]);
  }
  if (type == ShaderUniformType::UVec2) {
    std::array<std::uint32_t, 2> v{};
    return ReadUintTable(t, v) && matReg.SetParamUVec2(id, name, v[0], v[1]);
  }
  if (type == ShaderUniformType::UVec4) {
    std::array<std::uint32_t, 4> v{};
    return ReadUintTable(t, v) && matReg.SetParamUVec4(id, name, v[0], v[1], v[2], v[3]);
  }
  if (type == ShaderUniformType::Mat4) {
    std::array<float, 16> m{};
    for (std::size_t i = 0; i < 16; ++i) m[i] = t.get_or(static_cast<int>(i + 1), 0.0f);
    return matReg.SetParamMat4(id, name, m.data());
  }
  return false;
}

bool DispatchSetParamObject(MaterialRegistry& matReg, const MaterialRegistry::MaterialId id, const std::string& name,
                            const sol::object& val) {
  const auto* refl = matReg.GetMaterialReflection(id);
  const auto* field = (refl != nullptr) ? refl->FindField(name) : nullptr;
  if (field == nullptr) {
    return matReg.SetParamFloat(id, name, 0.0f);  // Triggers throttled unknown-param / missing-reflection warning.
  }
  if (val.is<sol::table>()) {
    return DispatchSetParamTable(matReg, id, name, field->type, val.as<sol::table>());
  }
  if (!val.is<double>()) {
    return false;
  }
  const double num = val.as<double>();
  if (field->type == ShaderUniformType::Int) {
    std::int32_t iv = 0;
    return TryDoubleToInt32(num, iv) && matReg.SetParamInt(id, name, iv);
  }
  if (field->type == ShaderUniformType::Uint) {
    std::uint32_t uv = 0;
    return TryDoubleToUint32(num, uv) && matReg.SetParamUint(id, name, uv);
  }
  return matReg.SetParamFloat(id, name, static_cast<float>(num));
}

void ApplyCreateOptions(MaterialRegistry& matReg, const MaterialRegistry::MaterialId id,
                        const sol::optional<sol::table>& opts) {
  if (id == 0 || !opts.has_value()) {
    return;
  }
  const sol::table& t = *opts;
  for (std::uint32_t slot = 0; slot < static_cast<std::uint32_t>(MaterialRegistry::kMaxExtraSamplers); ++slot) {
    const std::string texKey = "texture_" + std::to_string(slot);
    const std::string scaleKey = "scale_mode_" + std::to_string(slot);
    if (const auto texId = t.get<sol::optional<std::string>>(texKey); texId.has_value() && !texId->empty()) {
      const auto scaleStr = t.get<sol::optional<std::string>>(scaleKey);
      matReg.SetMaterialTexture(id, slot, *texId, ParseScaleMode(scaleStr));
    }
  }
  if (const auto textures = t.get<sol::optional<sol::table>>("textures"); textures.has_value()) {
    textures->for_each([&](const sol::object& k, const sol::object& v) {
      if (k.is<std::string>() && v.is<std::string>()) {
        matReg.SetParamTexture(id, k.as<std::string>(), v.as<std::string>());
      }
    });
  }
  if (const auto params = t.get<sol::optional<sol::table>>("params"); params.has_value()) {
    params->for_each([&](const sol::object& k, const sol::object& v) {
      if (k.is<std::string>()) {
        DispatchSetParamObject(matReg, id, k.as<std::string>(), v);
      }
    });
  }
}

bool LuaIsSupported(LuaBindingContext& ctx) {
  if (ctx.IsBakeMode()) {
    return false;
  }
  if (const Registry* reg = ctx.GetRegistry()) {
    if (const auto* cfg = reg->TryGet<GameConfig>()) {
      if (cfg->GetEngineOptions().headless) {
        return false;
      }
    }
  }
  const auto* matReg = EnsureMaterialRegistry(ctx);
  return matReg != nullptr && matReg->IsGpuSupported();
}

int LuaLoadShader(LuaBindingContext& ctx, const std::string& shaderId, const sol::optional<sol::object>& pathOrOpts,
                  const sol::optional<sol::table>& extraOpts) {
  auto* matReg = EnsureMaterialRegistry(ctx);
  if (matReg == nullptr || shaderId.empty()) {
    return 0;
  }
  return static_cast<int>(matReg->LoadShader(shaderId, ParseShaderLoadOptions(shaderId, pathOrOpts, extraOpts)));
}

int LuaCreateMaterial(LuaBindingContext& ctx, const sol::object& shaderIdOrHandle,
                      const sol::optional<sol::table>& opts) {
  auto* matReg = EnsureMaterialRegistry(ctx);
  if (matReg == nullptr) {
    return 0;
  }
  MaterialRegistry::MaterialId id = 0;
  if (shaderIdOrHandle.is<std::string>()) {
    id = matReg->CreateMaterial(shaderIdOrHandle.as<std::string>());
  } else if (const auto h = octarine::lua_safe::TryObjectToIntegral<int>(shaderIdOrHandle);
             h.has_value() && *h > 0 && *h <= 65535) {
    id = matReg->CreateMaterial(static_cast<MaterialRegistry::ShaderHandle>(*h));
  }
  ApplyCreateOptions(*matReg, id, opts);
  return static_cast<int>(id);
}

int LuaCloneMaterial(LuaBindingContext& ctx, const int sourceMaterialId) {
  auto* matReg = EnsureMaterialRegistry(ctx);
  if (matReg == nullptr || sourceMaterialId <= 0 || sourceMaterialId > 255) {
    return 0;
  }
  return static_cast<int>(matReg->CloneMaterial(static_cast<MaterialRegistry::MaterialId>(sourceMaterialId)));
}

bool LuaDestroyMaterial(LuaBindingContext& ctx, const int materialId) {
  auto* matReg = EnsureMaterialRegistry(ctx);
  if (matReg == nullptr || materialId <= 0 || materialId > 255) {
    return false;
  }
  return matReg->DestroyMaterial(static_cast<MaterialRegistry::MaterialId>(materialId));
}

void LuaClearMaterials(LuaBindingContext& ctx) {
  if (auto* matReg = EnsureMaterialRegistry(ctx)) {
    matReg->ClearMaterials();
  }
  if (Registry* reg = ctx.GetRegistry()) {
    if (auto* rq = reg->TryGet<RenderQueue>()) {
      rq->ResetLayerMaterials();
    }
  }
}

bool LuaReloadShader([[maybe_unused]] LuaBindingContext& ctx, [[maybe_unused]] const sol::object& shaderIdOrHandle) {
#ifdef OCTARINE_SHIPPED
  return false;
#else
  auto* matReg = EnsureMaterialRegistry(ctx);
  if (matReg == nullptr) return false;
  if (shaderIdOrHandle.is<std::string>()) {
    return matReg->ReloadShader(shaderIdOrHandle.as<std::string>());
  }
  if (const auto h = octarine::lua_safe::TryObjectToIntegral<int>(shaderIdOrHandle);
      h.has_value() && *h > 0 && *h <= 65535) {
    return matReg->ReloadShader(static_cast<MaterialRegistry::ShaderHandle>(*h));
  }
  return false;
#endif
}

void BindLifecycleFunctions(sol::table& matTbl, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "is_supported", [&ctx]() { return LuaIsSupported(ctx); });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "load_shader",
                                 [&ctx](const std::string& shaderId, const sol::optional<sol::object>& pathOrOpts,
                                        const sol::optional<sol::table>& extraOpts) {
                                   return LuaLoadShader(ctx, shaderId, pathOrOpts, extraOpts);
                                 });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "reload_shader", [&ctx](const sol::object& shaderIdOrHandle) {
    return LuaReloadShader(ctx, shaderIdOrHandle);
  });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "create",
                                 [&ctx](const sol::object& shaderIdOrHandle, const sol::optional<sol::table>& opts) {
                                   return LuaCreateMaterial(ctx, shaderIdOrHandle, opts);
                                 });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "clone", [&ctx](const int sourceMaterialId) {
    return LuaCloneMaterial(ctx, sourceMaterialId);
  });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "destroy",
                                 [&ctx](const int materialId) { return LuaDestroyMaterial(ctx, materialId); });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "clear", [&ctx]() { LuaClearMaterials(ctx); });
}

bool LuaSetTexture(LuaBindingContext& ctx, const int materialId, const int slotIndex, const std::string& textureAssetId,
                   const sol::optional<std::string>& scaleMode) {
  auto* matReg = EnsureMaterialRegistry(ctx);
  if (matReg == nullptr || materialId <= 0 || materialId > 255 || slotIndex < 0) {
    return false;
  }
  return matReg->SetMaterialTexture(static_cast<MaterialRegistry::MaterialId>(materialId),
                                    static_cast<std::uint32_t>(slotIndex), textureAssetId, ParseScaleMode(scaleMode));
}

bool LuaSetUniform(LuaBindingContext& ctx, const int materialId, const int slotOrOffset, const float x,
                   const sol::optional<float>& y, const sol::optional<float>& z, const sol::optional<float>& w) {
  auto* matReg = EnsureMaterialRegistry(ctx);
  if (matReg == nullptr || materialId <= 0 || materialId > 255 || slotOrOffset < 0) {
    return false;
  }
  const auto id = static_cast<MaterialRegistry::MaterialId>(materialId);
  const std::uint32_t offset = ResolveByteOffset(slotOrOffset);
  if (z.has_value() || w.has_value()) {
    return matReg->SetUniformVec4(id, offset, x, y.value_or(0.0f), z.value_or(0.0f), w.value_or(0.0f));
  }
  if (y.has_value()) {
    return matReg->SetUniformVec2(id, offset, x, *y);
  }
  return matReg->SetUniformFloat(id, offset, x);
}

bool LuaSetUniformBlock(LuaBindingContext& ctx, const int materialId, const sol::variadic_args& va) {
  auto* matReg = EnsureMaterialRegistry(ctx);
  if (matReg == nullptr || materialId <= 0 || materialId > 255) {
    return false;
  }
  std::array<float, MaterialRegistry::kMaxUniformBytes / sizeof(float)> values{};
  std::size_t count = 0;
  for (const auto& arg : va) {
    if (count >= values.size()) {
      break;
    }
    if (arg.is<float>()) {
      values[count++] = arg.as<float>();
    }
  }
  if (count == 0) {
    return false;
  }
  return matReg->SetUniformBytes(static_cast<MaterialRegistry::MaterialId>(materialId), 0u, values.data(),
                                 static_cast<std::uint32_t>(count * sizeof(float)));
}

bool DispatchSetParamVec4(MaterialRegistry& matReg, const MaterialRegistry::MaterialId id, const std::string& name,
                          const double x, const double y, const double z, const double w) {
  const auto* refl = matReg.GetMaterialReflection(id);
  const auto* field = (refl != nullptr) ? refl->FindField(name) : nullptr;
  if (field != nullptr && field->type == ShaderUniformType::IVec4) {
    std::int32_t ix = 0;
    std::int32_t iy = 0;
    std::int32_t iz = 0;
    std::int32_t iw = 0;
    return TryDoubleToInt32(x, ix) && TryDoubleToInt32(y, iy) && TryDoubleToInt32(z, iz) && TryDoubleToInt32(w, iw) &&
           matReg.SetParamIVec4(id, name, ix, iy, iz, iw);
  }
  if (field != nullptr && field->type == ShaderUniformType::UVec4) {
    std::uint32_t ux = 0;
    std::uint32_t uy = 0;
    std::uint32_t uz = 0;
    std::uint32_t uw = 0;
    return TryDoubleToUint32(x, ux) && TryDoubleToUint32(y, uy) && TryDoubleToUint32(z, uz) &&
           TryDoubleToUint32(w, uw) && matReg.SetParamUVec4(id, name, ux, uy, uz, uw);
  }
  return matReg.SetParamVec4(id, name, static_cast<float>(x), static_cast<float>(y), static_cast<float>(z),
                             static_cast<float>(w));
}

bool DispatchSetParamVec2(MaterialRegistry& matReg, const MaterialRegistry::MaterialId id, const std::string& name,
                          const double x, const double y) {
  const auto* refl = matReg.GetMaterialReflection(id);
  const auto* field = (refl != nullptr) ? refl->FindField(name) : nullptr;
  if (field != nullptr && field->type == ShaderUniformType::IVec2) {
    std::int32_t ix = 0;
    std::int32_t iy = 0;
    return TryDoubleToInt32(x, ix) && TryDoubleToInt32(y, iy) && matReg.SetParamIVec2(id, name, ix, iy);
  }
  if (field != nullptr && field->type == ShaderUniformType::UVec2) {
    std::uint32_t ux = 0;
    std::uint32_t uy = 0;
    return TryDoubleToUint32(x, ux) && TryDoubleToUint32(y, uy) && matReg.SetParamUVec2(id, name, ux, uy);
  }
  return matReg.SetParamVec2(id, name, static_cast<float>(x), static_cast<float>(y));
}

bool LuaSetParam(LuaBindingContext& ctx, const int materialId, const std::string& name, const sol::object& valOrX,
                 const sol::optional<double>& y, const sol::optional<double>& z, const sol::optional<double>& w) {
  auto* matReg = EnsureMaterialRegistry(ctx);
  if (matReg == nullptr || materialId <= 0 || materialId > 255 || name.empty()) return false;
  const auto id = static_cast<MaterialRegistry::MaterialId>(materialId);
  if (z.has_value() || w.has_value()) {
    if (!valOrX.is<double>()) return false;
    return DispatchSetParamVec4(*matReg, id, name, valOrX.as<double>(), y.value_or(0.0), z.value_or(0.0),
                                w.value_or(0.0));
  }
  if (y.has_value()) {
    if (!valOrX.is<double>()) return false;
    return DispatchSetParamVec2(*matReg, id, name, valOrX.as<double>(), *y);
  }
  return DispatchSetParamObject(*matReg, id, name, valOrX);
}

bool LuaSetParamTexture(LuaBindingContext& ctx, const int materialId, const std::string& name,
                        const std::string& textureAssetId, const sol::optional<std::string>& scaleMode) {
  auto* matReg = EnsureMaterialRegistry(ctx);
  if (matReg == nullptr || materialId <= 0 || materialId > 255 || name.empty()) return false;
  return matReg->SetParamTexture(static_cast<MaterialRegistry::MaterialId>(materialId), name, textureAssetId,
                                 ParseScaleMode(scaleMode));
}

void BindUniformAndTextureFunctions(sol::table& matTbl, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "set_texture",
                                 [&ctx](const int materialId, const int slotIndex, const std::string& textureAssetId,
                                        const sol::optional<std::string>& scaleMode) {
                                   return LuaSetTexture(ctx, materialId, slotIndex, textureAssetId, scaleMode);
                                 });
  LuaSchemaRegistry::SetFunction(
      matTbl, "materials", "set_param",
      [&ctx](const int materialId, const std::string& name, const sol::object& valOrX, const sol::optional<double>& y,
             const sol::optional<double>& z,
             const sol::optional<double>& w) { return LuaSetParam(ctx, materialId, name, valOrX, y, z, w); });
  LuaSchemaRegistry::SetFunction(
      matTbl, "materials", "set_param_texture",
      [&ctx](const int materialId, const std::string& name, const std::string& textureAssetId,
             const sol::optional<std::string>& scaleMode) {
        return LuaSetParamTexture(ctx, materialId, name, textureAssetId, scaleMode);
      });
  LuaSchemaRegistry::SetFunction(
      matTbl, "materials", "set_uniform_float", [&ctx](const int materialId, const int slotOrOffset, const float v0) {
        return LuaSetUniform(ctx, materialId, slotOrOffset, v0, std::nullopt, std::nullopt, std::nullopt);
      });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "set_uniform_vec2",
                                 [&ctx](const int materialId, const int slotOrOffset, const float x, const float y) {
                                   return LuaSetUniform(ctx, materialId, slotOrOffset, x, y, std::nullopt,
                                                        std::nullopt);
                                 });
  LuaSchemaRegistry::SetFunction(
      matTbl, "materials", "set_uniform_vec4",
      [&ctx](const int materialId, const int slotOrOffset, const float x, const float y, const float z, const float w) {
        return LuaSetUniform(ctx, materialId, slotOrOffset, x, y, z, w);
      });
  LuaSchemaRegistry::SetFunction(
      matTbl, "materials", "set_uniform",
      [&ctx](const int materialId, const int slotOrOffset, const float x, const sol::optional<float>& y,
             const sol::optional<float>& z,
             const sol::optional<float>& w) { return LuaSetUniform(ctx, materialId, slotOrOffset, x, y, z, w); });
  LuaSchemaRegistry::SetFunction(
      matTbl, "materials", "set_uniform_block",
      [&ctx](const int materialId, const sol::variadic_args& va) { return LuaSetUniformBlock(ctx, materialId, va); });
}

void LuaSetLayerMaterial(LuaBindingContext& ctx, const int layer, const int materialId) {
  if (layer < 0) {
    return;
  }
  if (Registry* reg = ctx.GetRegistry()) {
    if (auto* rq = reg->TryGet<RenderQueue>()) {
      rq->SetLayerMaterial(static_cast<unsigned int>(layer), ClampMaterialId(materialId));
    }
  }
}

int LuaGetLayerMaterial(LuaBindingContext& ctx, const int layer) {
  if (layer < 0) {
    return 0;
  }
  if (const Registry* reg = ctx.GetRegistry()) {
    if (const auto* rq = reg->TryGet<RenderQueue>()) {
      return static_cast<int>(rq->GetLayerMaterial(static_cast<unsigned int>(layer)));
    }
  }
  return 0;
}

void LuaSetPostProcess(LuaBindingContext& ctx, const int materialId) {
  if (auto* matReg = EnsureMaterialRegistry(ctx)) {
    matReg->SetPostProcessMaterial(ClampMaterialId(materialId));
  }
}

int LuaGetPostProcess(LuaBindingContext& ctx) {
  if (const auto* matReg = EnsureMaterialRegistry(ctx)) {
    return static_cast<int>(matReg->GetPostProcessMaterial());
  }
  return 0;
}

void LuaSetWorldPostProcess(LuaBindingContext& ctx, const int materialId,
                            const sol::optional<SafeInt<int>>& maxLayerOpt) {
  if (auto* matReg = EnsureMaterialRegistry(ctx)) {
    const int maxLayer = std::max(0, maxLayerOpt.has_value() ? maxLayerOpt->value : 97);
    matReg->SetWorldPostProcess(ClampMaterialId(materialId), static_cast<unsigned int>(maxLayer));
  }
}

int LuaGetWorldPostProcess(LuaBindingContext& ctx) {
  if (const auto* matReg = EnsureMaterialRegistry(ctx)) {
    return static_cast<int>(matReg->GetWorldPostProcessMaterial());
  }
  return 0;
}

void LuaSetBloom(LuaBindingContext& ctx, const sol::object& optsObj) {
  auto* matReg = EnsureMaterialRegistry(ctx);
  if (matReg == nullptr) return;
  if (!optsObj.is<sol::table>()) {
    matReg->SetBloomConfig(MaterialRegistry::BloomConfig{});
    return;
  }
  const sol::table t = optsObj.as<sol::table>();
  MaterialRegistry::BloomConfig cfg{};
  cfg.extractMat = ClampMaterialId(ReadIntegralOr<int>(t, "extract", 0));
  cfg.blurHMat = ClampMaterialId(ReadIntegralOr<int>(t, "blur_h", 0));
  cfg.blurVMat = ClampMaterialId(ReadIntegralOr<int>(t, "blur_v", 0));
  cfg.compositeMat = ClampMaterialId(ReadIntegralOr<int>(t, "composite", 0));
  cfg.maxWorldLayer = static_cast<unsigned int>(std::max(0, ReadIntegralOr<int>(t, "max_layer", 97)));
  const float rawScale = t.get_or("scale", MaterialRegistry::kDefaultBloomResolutionScale);
  cfg.resolutionScale = MaterialRegistry::SanitizeBloomScale(rawScale);
  cfg.enabled = t.get_or("enabled", true);
  cfg.fuseWithWorldPost = t.get_or("fuse_with_world_post", false);
  const int rawBloomSlot = ReadIntegralOr<int>(t, "world_post_bloom_slot", 0);
  cfg.worldPostBloomSlot = static_cast<std::uint8_t>(
      std::clamp(rawBloomSlot, 0, static_cast<int>(MaterialRegistry::kMaxExtraSamplers - 1U)));
  matReg->SetBloomConfig(cfg);
}

void LuaSetBloomEnabled(LuaBindingContext& ctx, const bool enabled) {
  if (auto* matReg = EnsureMaterialRegistry(ctx)) {
    matReg->SetBloomEnabled(enabled);
  }
}

void BindLayerAndPostProcessFunctions(sol::table& matTbl, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(
      matTbl, "materials", "set_layer_material",
      [&ctx](const int layer, const int materialId) { LuaSetLayerMaterial(ctx, layer, materialId); });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "get_layer_material",
                                 [&ctx](const int layer) { return LuaGetLayerMaterial(ctx, layer); });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "set_post_process",
                                 [&ctx](const int materialId) { LuaSetPostProcess(ctx, materialId); });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "get_post_process", [&ctx]() { return LuaGetPostProcess(ctx); });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "set_world_post_process",
                                 [&ctx](const int materialId, const sol::optional<SafeInt<int>>& maxLayerOpt) {
                                   LuaSetWorldPostProcess(ctx, materialId, maxLayerOpt);
                                 });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "get_world_post_process",
                                 [&ctx]() { return LuaGetWorldPostProcess(ctx); });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "set_bloom",
                                 [&ctx](const sol::object& optsObj) { LuaSetBloom(ctx, optsObj); });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "set_bloom_enabled",
                                 [&ctx](const bool enabled) { LuaSetBloomEnabled(ctx, enabled); });
}

}  // namespace

void LuaModuleBinding<MaterialsModule>::install(sol::state& lua, LuaBindingContext& ctx) {
  sol::table matTbl = lua.create_table();
  BindLifecycleFunctions(matTbl, ctx);
  BindUniformAndTextureFunctions(matTbl, ctx);
  BindLayerAndPostProcessFunctions(matTbl, ctx);
  lua["materials"] = matTbl;
}
