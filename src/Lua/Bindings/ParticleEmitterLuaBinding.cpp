#include "Lua/Bindings/ParticleEmitterLuaBinding.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

#include "AssetManager/AssetManager.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/PositionComponent.h"
#include "ECS/Registry.h"
#include "General/BlendMode.h"
#include "General/Constants.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/LuaSchemaRegistry.h"
#include "Systems/ParticleSimulationSystem.h"

namespace {
using octarine::lua_schema::LuaSchemaRegistry;

void ApplyColorFields(const sol::table& t, ParticleEmitterComponent& emitter) {
  using namespace LuaComponentHelpers;
  const auto startCol = SafeGetColor(t, "start_color", Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max,
                                     Constants::kUint8Max);
  emitter.startR = static_cast<std::uint8_t>(std::clamp(SafeGetOptionalValue<int>(t, "start_r", startCol.r), 0, 255));
  emitter.startG = static_cast<std::uint8_t>(std::clamp(SafeGetOptionalValue<int>(t, "start_g", startCol.g), 0, 255));
  emitter.startB = static_cast<std::uint8_t>(std::clamp(SafeGetOptionalValue<int>(t, "start_b", startCol.b), 0, 255));
  emitter.startAlpha =
      static_cast<std::uint8_t>(std::clamp(SafeGetOptionalValue<int>(t, "start_alpha", startCol.a), 0, 255));

  const auto endCol = SafeGetColor(t, "end_color", emitter.startR, emitter.startG, emitter.startB, 0);
  emitter.endR = static_cast<std::uint8_t>(std::clamp(SafeGetOptionalValue<int>(t, "end_r", endCol.r), 0, 255));
  emitter.endG = static_cast<std::uint8_t>(std::clamp(SafeGetOptionalValue<int>(t, "end_g", endCol.g), 0, 255));
  emitter.endB = static_cast<std::uint8_t>(std::clamp(SafeGetOptionalValue<int>(t, "end_b", endCol.b), 0, 255));
  emitter.endAlpha = static_cast<std::uint8_t>(std::clamp(SafeGetOptionalValue<int>(t, "end_alpha", endCol.a), 0, 255));
}

std::uint32_t LuaEmitBurstOnEntity(LuaBindingContext& ctx, const Entity entity, const int count) {
  Registry* reg = ctx.GetRegistry();
  if (reg == nullptr || count <= 0 || !reg->IsAlive(entity)) {
    return 0u;
  }
  auto* emitter = reg->TryGetComponentPtr<ParticleEmitterComponent>(entity);
  if (emitter == nullptr) {
    return 0u;
  }

  auto& pool = ParticlePool::Ensure(*reg);
  if (emitter->textureId == 0u && !emitter->textureAssetId.empty()) {
    emitter->textureId = pool.ResolveTexture(reg->TryGet<AssetManager>(), emitter->textureAssetId);
  }

  glm::vec2 origin{0.0f, 0.0f};
  if (const auto* global = reg->TryGetComponentPtr<GlobalTransformComponent>(entity)) {
    origin = global->position;
  } else if (const auto* pos = reg->TryGetComponentPtr<PositionComponent>(entity)) {
    origin = pos->value;
  }
  return pool.Emit(origin.x + emitter->offsetX, origin.y + emitter->offsetY, *emitter,
                   static_cast<std::uint32_t>(count), entity.id);
}

std::uint32_t LuaEmitBurstAt(LuaBindingContext& ctx, const float x, const float y,
                             const sol::optional<sol::table>& configOpt, const int count) {
  Registry* reg = ctx.GetRegistry();
  if (reg == nullptr || count <= 0) {
    return 0u;
  }

  ParticleEmitterComponent cfg{};
  if (configOpt.has_value()) {
    cfg = LuaBinding<ParticleEmitterComponent>::fromLua(*configOpt);
  }

  auto& pool = ParticlePool::Ensure(*reg);
  if (cfg.textureId == 0u && !cfg.textureAssetId.empty()) {
    cfg.textureId = pool.ResolveTexture(reg->TryGet<AssetManager>(), cfg.textureAssetId);
  }
  return pool.Emit(x + cfg.offsetX, y + cfg.offsetY, cfg, static_cast<std::uint32_t>(count));
}

}  // namespace

ParticleEmitterComponent LuaBinding<ParticleEmitterComponent>::fromLua(const sol::object& data) {
  const auto t = data.as<sol::table>();
  using namespace LuaComponentHelpers;

  ParticleEmitterComponent emitter{};
  emitter.enabled = SafeGetOptionalValue<bool>(t, "enabled", true);
  emitter.oneShot = SafeGetOptionalValue<bool>(t, "one_shot", false);
  emitter.isFixed = SafeGetOptionalValue<bool>(t, "fixed", false);

  emitter.emissionRate = std::max(0.0f, SafeGetOptionalValue<float>(t, "emission_rate", 0.0f));
  emitter.burstCount = static_cast<std::uint32_t>(std::max(0, SafeGetOptionalValue<int>(t, "burst_count", 0)));
  emitter.maxParticles = static_cast<std::uint32_t>(std::max(0, SafeGetOptionalValue<int>(t, "max_particles", 0)));

  emitter.offsetX = SafeGetOptionalValue<float>(t, "offset_x", 0.0f);
  emitter.offsetY = SafeGetOptionalValue<float>(t, "offset_y", 0.0f);
  emitter.spawnRadius = std::max(0.0f, SafeGetOptionalValue<float>(t, "spawn_radius", 0.0f));

  emitter.minSpeed = SafeGetOptionalValue<float>(t, "min_speed", 20.0f);
  emitter.maxSpeed = SafeGetOptionalValue<float>(t, "max_speed", 80.0f);
  emitter.minAngleRad = SafeGetOptionalValue<float>(t, "min_angle_rad", 0.0f);
  emitter.maxAngleRad = SafeGetOptionalValue<float>(t, "max_angle_rad", 6.2831853f);
  emitter.gravityX = SafeGetOptionalValue<float>(t, "gravity_x", 0.0f);
  emitter.gravityY = SafeGetOptionalValue<float>(t, "gravity_y", 0.0f);
  emitter.drag = std::max(0.0f, SafeGetOptionalValue<float>(t, "drag", 0.0f));

  emitter.minLifetime = std::max(0.001f, SafeGetOptionalValue<float>(t, "min_lifetime", 0.3f));
  emitter.maxLifetime = std::max(emitter.minLifetime, SafeGetOptionalValue<float>(t, "max_lifetime", 0.8f));
  emitter.startSize = std::max(0.0f, SafeGetOptionalValue<float>(t, "start_size", 4.0f));
  emitter.endSize = std::max(0.0f, SafeGetOptionalValue<float>(t, "end_size", 0.0f));

  ApplyColorFields(t, emitter);

  emitter.minRotation = SafeGetOptionalValue<float>(t, "min_rotation", 0.0f);
  emitter.maxRotation = SafeGetOptionalValue<float>(t, "max_rotation", 0.0f);
  emitter.minAngularVel = SafeGetOptionalValue<float>(t, "min_angular_vel", 0.0f);
  emitter.maxAngularVel = SafeGetOptionalValue<float>(t, "max_angular_vel", 0.0f);

  emitter.textureAssetId = SafeGetOptionalValue<std::string>(t, "texture_asset_id", "");
  emitter.layer = SafeGetOptionalValue<int>(t, "layer", 50);
  emitter.blendMode = octarine::BlendModeFromString(SafeGetOptionalValue<std::string>(t, "blend_mode", "blend"));
  emitter.materialId = static_cast<std::uint8_t>(std::clamp(SafeGetOptionalValue<int>(t, "material_id", 0), 0, 255));
  return emitter;
}

void LuaBinding<ParticleEmitterComponent>::bindUsertype(sol::state& lua) {
  lua.new_usertype<ParticleEmitterComponent>(
      kUsertypeName, sol::no_constructor, "enabled", &ParticleEmitterComponent::enabled, "one_shot",
      &ParticleEmitterComponent::oneShot, "fixed", &ParticleEmitterComponent::isFixed, "emission_rate",
      &ParticleEmitterComponent::emissionRate, "burst_count", &ParticleEmitterComponent::burstCount, "max_particles",
      &ParticleEmitterComponent::maxParticles, "offset_x", &ParticleEmitterComponent::offsetX, "offset_y",
      &ParticleEmitterComponent::offsetY, "spawn_radius", &ParticleEmitterComponent::spawnRadius, "min_speed",
      &ParticleEmitterComponent::minSpeed, "max_speed", &ParticleEmitterComponent::maxSpeed, "min_angle_rad",
      &ParticleEmitterComponent::minAngleRad, "max_angle_rad", &ParticleEmitterComponent::maxAngleRad, "gravity_x",
      &ParticleEmitterComponent::gravityX, "gravity_y", &ParticleEmitterComponent::gravityY, "drag",
      &ParticleEmitterComponent::drag, "min_lifetime", &ParticleEmitterComponent::minLifetime, "max_lifetime",
      &ParticleEmitterComponent::maxLifetime, "start_size", &ParticleEmitterComponent::startSize, "end_size",
      &ParticleEmitterComponent::endSize, "layer", &ParticleEmitterComponent::layer, "texture_asset_id",
      sol::property([](const ParticleEmitterComponent& c) -> const std::string& { return c.textureAssetId; },
                    [](ParticleEmitterComponent& c, std::string id) {
                      if (c.textureAssetId != id) {
                        c.textureAssetId = std::move(id);
                        c.textureId = 0u;
                      }
                    }),
      "blend_mode",
      sol::property([](const ParticleEmitterComponent& c) { return octarine::ToString(c.blendMode); },
                    [](ParticleEmitterComponent& c, const std::string_view mode) {
                      c.blendMode = octarine::BlendModeFromString(mode, c.blendMode);
                    }),
      "material_id",
      sol::property([](const ParticleEmitterComponent& c) { return static_cast<int>(c.materialId); },
                    [](ParticleEmitterComponent& c, const int id) {
                      c.materialId = static_cast<std::uint8_t>(std::clamp(id, 0, 255));
                    }));
}

void LuaModuleBinding<ParticlesModule>::install(sol::state& lua, LuaBindingContext& ctx) {
  sol::table tbl = lua.create_table();

  LuaSchemaRegistry::SetFunction(tbl, "particles", "emit_burst", [&ctx](const Entity entity, const int count) -> int {
    return static_cast<int>(LuaEmitBurstOnEntity(ctx, entity, count));
  });

  LuaSchemaRegistry::SetFunction(
      tbl, "particles", "emit_burst_at",
      [&ctx](const float x, const float y, const sol::optional<sol::table>& configOpt, const int count) -> int {
        return static_cast<int>(LuaEmitBurstAt(ctx, x, y, configOpt, count));
      });

  LuaSchemaRegistry::SetFunction(tbl, "particles", "active_count", [&ctx]() -> int {
    const Registry* reg = ctx.GetRegistry();
    const auto* pool = (reg != nullptr) ? reg->TryGet<ParticlePool>() : nullptr;
    return pool != nullptr ? static_cast<int>(pool->ActiveCount()) : 0;
  });

  LuaSchemaRegistry::SetFunction(tbl, "particles", "capacity", [&ctx]() -> int {
    const Registry* reg = ctx.GetRegistry();
    const auto* pool = (reg != nullptr) ? reg->TryGet<ParticlePool>() : nullptr;
    return pool != nullptr ? static_cast<int>(pool->Capacity()) : 0;
  });

  LuaSchemaRegistry::SetFunction(tbl, "particles", "clear", [&ctx]() {
    if (Registry* reg = ctx.GetRegistry()) {
      if (auto* pool = reg->TryGet<ParticlePool>()) {
        pool->Clear();
      }
    }
  });

  LuaSchemaRegistry::SetFunction(tbl, "particles", "set_seed", [&ctx](const std::uint32_t seed) {
    if (Registry* reg = ctx.GetRegistry()) {
      ParticlePool::Ensure(*reg).SetSeed(seed);
    }
  });

  lua["particles"] = tbl;
}
