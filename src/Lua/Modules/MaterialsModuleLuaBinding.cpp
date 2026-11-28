#include "Lua/Modules/MaterialsModuleLuaBinding.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>

#include "AssetManager/AssetManager.h"
#include "ECS/Registry.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/LuaSchemaRegistry.h"
#include "Renderer/MaterialRegistry.h"
#include "Renderer/RenderQueue.h"

namespace {
using octarine::lua_schema::LuaSchemaRegistry;

MaterialRegistry* EnsureMaterialRegistry(LuaBindingContext& ctx) {
  Registry* reg = ctx.GetRegistry();
  if (reg == nullptr) {
    return nullptr;
  }
  if (auto* existing = reg->TryGet<MaterialRegistry>()) {
    return existing;
  }
  AssetManager* assets = reg->TryGet<AssetManager>();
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
  if (const auto s = t.get<sol::optional<std::uint32_t>>("samplers"); s.has_value()) {
    opts.numSamplers = std::max(1u, *s);
  } else if (const auto ns = t.get<sol::optional<std::uint32_t>>("num_samplers"); ns.has_value()) {
    opts.numSamplers = std::max(1u, *ns);
  }
  if (const auto u = t.get<sol::optional<std::uint32_t>>("uniform_buffers"); u.has_value()) {
    opts.numUniformBuffers = *u;
  } else if (const auto nu = t.get<sol::optional<std::uint32_t>>("num_uniform_buffers"); nu.has_value()) {
    opts.numUniformBuffers = *nu;
  }
  if (const auto ep = t.get<sol::optional<std::string>>("entrypoint"); ep.has_value()) {
    opts.entrypoint = *ep;
  }
}

ShaderLoadOptions ParseShaderLoadOptions(const std::string& shaderId, const sol::optional<sol::object>& pathOrOpts,
                                         const sol::optional<sol::table>& extraOpts) {
  ShaderLoadOptions opts;
  opts.path = shaderId;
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
  } else if (shaderIdOrHandle.is<int>()) {
    const int h = shaderIdOrHandle.as<int>();
    if (h > 0 && h <= 65535) {
      id = matReg->CreateMaterial(static_cast<MaterialRegistry::ShaderHandle>(h));
    }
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

void BindLifecycleFunctions(sol::table& matTbl, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "is_supported", [&ctx]() { return LuaIsSupported(ctx); });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "load_shader",
                                 [&ctx](const std::string& shaderId, const sol::optional<sol::object>& pathOrOpts,
                                        const sol::optional<sol::table>& extraOpts) {
                                   return LuaLoadShader(ctx, shaderId, pathOrOpts, extraOpts);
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

void BindUniformAndTextureFunctions(sol::table& matTbl, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "set_texture",
                                 [&ctx](const int materialId, const int slotIndex, const std::string& textureAssetId,
                                        const sol::optional<std::string>& scaleMode) {
                                   return LuaSetTexture(ctx, materialId, slotIndex, textureAssetId, scaleMode);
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

void BindLayerAndPostProcessFunctions(sol::table& matTbl, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(
      matTbl, "materials", "set_layer_material",
      [&ctx](const int layer, const int materialId) { LuaSetLayerMaterial(ctx, layer, materialId); });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "get_layer_material",
                                 [&ctx](const int layer) { return LuaGetLayerMaterial(ctx, layer); });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "set_post_process",
                                 [&ctx](const int materialId) { LuaSetPostProcess(ctx, materialId); });
  LuaSchemaRegistry::SetFunction(matTbl, "materials", "get_post_process", [&ctx]() { return LuaGetPostProcess(ctx); });
}

}  // namespace

void LuaModuleBinding<MaterialsModule>::install(sol::state& lua, LuaBindingContext& ctx) {
  sol::table matTbl = lua.create_table();
  BindLifecycleFunctions(matTbl, ctx);
  BindUniformAndTextureFunctions(matTbl, ctx);
  BindLayerAndPostProcessFunctions(matTbl, ctx);
  lua["materials"] = matTbl;
}
