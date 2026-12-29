#include "Lua/Bindings/ParticleEmitterLuaBinding.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <tuple>

#include "AssetManager/AssetManager.h"
#include "ECS/Entity.h"
#include "ECS/Registry.h"
#include "Game/EngineContext.h"
#include "General/Color.h"
#include "General/Logger.h"
#include "Lua/HotReload/ParticleEffectHotReload.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/LuaSafeNumbers.h"
#include "Lua/LuaSchemaRegistry.h"
#include "Lua/Particles/ParticlePresetLoader.h"
#include "Renderer/MaterialRegistry.h"
#include "Systems/Particles/ParticleWorld.h"

namespace {

using octarine::lua_schema::LuaSchemaRegistry;
using octarine::particles::AttractorDesc;
using octarine::particles::AttractorHandle;
using octarine::particles::BurstParams;
using octarine::particles::EffectAuthoringData;
using octarine::particles::EffectId;
using octarine::particles::LoadPresetsFromDir;
using octarine::particles::LoadPresetsFromFile;
using octarine::particles::LoadPresetsResult;
using octarine::particles::ParticleEffectHotReload;
using octarine::particles::ParticleEmitterAttachment;
using octarine::particles::ParticleHandle;
using octarine::particles::ParticleWorld;
using octarine::particles::SpawnParams;

constexpr const char* kParticlesCtxRegistryKey = "__octarine_particles_binding_ctx";

[[nodiscard]] LuaBindingContext* TryGetParticlesCtx(lua_State* L) noexcept {
  if (L == nullptr) {
    return nullptr;
  }
  lua_getfield(L, LUA_REGISTRYINDEX, kParticlesCtxRegistryKey);
  auto* ctx = static_cast<LuaBindingContext*>(lua_touserdata(L, -1));
  lua_pop(L, 1);
  return ctx;
}

[[nodiscard]] ParticleWorld* TryGetWorld(LuaBindingContext& ctx) noexcept {
  Registry* reg = ctx.GetRegistry();
  return (reg != nullptr) ? reg->TryGet<ParticleWorld>() : nullptr;
}

[[nodiscard]] ParticleWorld* EnsureWorld(LuaBindingContext& ctx) {
  Registry* reg = ctx.GetRegistry();
  return (reg != nullptr) ? &ParticleWorld::Ensure(*reg) : nullptr;
}

[[nodiscard]] ParticleWorld* TryGetWorldFromState(const sol::this_state s) noexcept {
  LuaBindingContext* ctx = TryGetParticlesCtx(s.lua_state());
  return (ctx != nullptr) ? TryGetWorld(*ctx) : nullptr;
}

[[nodiscard]] AssetManager* TryGetAssets(LuaBindingContext& ctx) noexcept {
  Registry* reg = ctx.GetRegistry();
  if (reg == nullptr) {
    return nullptr;
  }
  if (auto* assets = reg->TryGet<AssetManager>()) {
    return assets;
  }
  if (const auto* ectx = reg->TryGet<EngineContext>()) {
    return ectx->assets;
  }
  return nullptr;
}

[[nodiscard]] MaterialRegistry* TryGetMaterials(LuaBindingContext& ctx) noexcept {
  Registry* reg = ctx.GetRegistry();
  if (reg == nullptr) {
    return nullptr;
  }
  if (auto* materials = reg->TryGet<MaterialRegistry>()) {
    return materials;
  }
  if (const auto* ectx = reg->TryGet<EngineContext>()) {
    return ectx->materials;
  }
  return nullptr;
}

void SyncWorldCaches(LuaBindingContext& ctx, ParticleWorld& world) {
  world.RefreshTextures(TryGetAssets(ctx));
  world.RefreshMaterials(TryGetMaterials(ctx));
}

[[nodiscard]] EffectId ResolveEffectIdArg(const ParticleWorld& world, const sol::object& idOrName) noexcept {
  if (idOrName.get_type() == sol::type::number) {
    const double v = idOrName.as<double>();
    if (std::isfinite(v) && v >= 1.0 && v <= static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
      return EffectId{static_cast<std::uint32_t>(v)};
    }
    return EffectId{};
  }
  if (idOrName.get_type() == sol::type::string) {
    return world.Effects().FindEffect(idOrName.as<std::string_view>());
  }
  return EffectId{};
}

[[nodiscard]] float SanitizeFinite(const float val, const float fallback) noexcept {
  return std::isfinite(val) ? val : fallback;
}

[[nodiscard]] std::optional<float> ReadOptionalFiniteFloat(const sol::table& t, const char* key) noexcept {
  const sol::object obj = t.get<sol::object>(key);
  if (obj.get_type() != sol::type::number) {
    return std::nullopt;
  }
  const double v = obj.as<double>();
  if (!std::isfinite(v) || std::abs(v) > static_cast<double>(std::numeric_limits<float>::max())) {
    return std::nullopt;
  }
  return static_cast<float>(v);
}

[[nodiscard]] std::optional<std::uint32_t> ReadOptionalNonNegUint32(const sol::table& t, const char* key) noexcept {
  const sol::object obj = t.get<sol::object>(key);
  if (obj.get_type() != sol::type::number) {
    return std::nullopt;
  }
  const double v = obj.as<double>();
  if (!std::isfinite(v) || v < 0.0) {
    return std::nullopt;
  }
  constexpr auto kMaxU32 = static_cast<double>(std::numeric_limits<std::uint32_t>::max());
  return static_cast<std::uint32_t>(std::min(v, kMaxU32));
}

[[nodiscard]] std::optional<std::uint64_t> ReadLuaUint64(const sol::object& obj) noexcept {
  if (obj.get_type() != sol::type::number) {
    return std::nullopt;
  }
  lua_State* L = obj.lua_state();
  obj.push(L);
  const bool isInt = lua_isinteger(L, -1) != 0;
  std::optional<std::uint64_t> out;
  if (isInt) {
    const lua_Integer iv = lua_tointeger(L, -1);
    if (iv >= 0) {
      out = static_cast<std::uint64_t>(iv);
    }
  } else {
    const lua_Number nv = lua_tonumber(L, -1);
    if (std::isfinite(nv) && nv >= 0.0 && nv < 18446744073709551616.0) {
      out = static_cast<std::uint64_t>(nv);
    }
  }
  lua_pop(L, 1);
  return out;
}

[[nodiscard]] AttractorHandle ResolveAttractorHandleArg(const sol::object& obj) noexcept {
  if (obj.is<AttractorHandle>()) {
    return obj.as<AttractorHandle>();
  }
  if (const auto raw = ReadLuaUint64(obj); raw.has_value() && *raw > 0ULL) {
    return AttractorHandle{*raw};
  }
  return AttractorHandle{};
}

[[nodiscard]] std::uint64_t ResolveEntityIdArg(const sol::object& obj) noexcept {
  if (obj.is<Entity>()) {
    return obj.as<Entity>().id;
  }
  if (const auto raw = ReadLuaUint64(obj); raw.has_value()) {
    return *raw;
  }
  return kInvalidEntityID;
}

[[nodiscard]] SDL_FColor NormalizeTintChannels(float r, float g, float b, float a) noexcept {
  r = SanitizeFinite(r, 1.0F);
  g = SanitizeFinite(g, 1.0F);
  b = SanitizeFinite(b, 1.0F);
  a = SanitizeFinite(a, 1.0F);
  if (r > 1.0F || g > 1.0F || b > 1.0F || a > 1.0F) {
    constexpr float kInv255 = 1.0F / 255.0F;
    r *= kInv255;
    g *= kInv255;
    b *= kInv255;
    a *= kInv255;
  }
  return SDL_FColor{std::clamp(r, 0.0F, 1.0F), std::clamp(g, 0.0F, 1.0F), std::clamp(b, 0.0F, 1.0F),
                    std::clamp(a, 0.0F, 1.0F)};
}

[[nodiscard]] SDL_FColor ParseTintObject(const sol::object& obj,
                                         const SDL_FColor fallback = SDL_FColor{1.0F, 1.0F, 1.0F, 1.0F}) noexcept {
  if (obj.is<octarine::Color>()) {
    const auto c = obj.as<octarine::Color>();
    constexpr float kInv255 = 1.0F / 255.0F;
    return SDL_FColor{static_cast<float>(c.r) * kInv255, static_cast<float>(c.g) * kInv255,
                      static_cast<float>(c.b) * kInv255, static_cast<float>(c.a) * kInv255};
  }
  if (obj.get_type() != sol::type::table) {
    return fallback;
  }
  const sol::table t = obj.as<sol::table>();
  float r = fallback.r;
  float g = fallback.g;
  float b = fallback.b;
  float a = fallback.a;
  if (t[1].valid() && t[2].valid() && t[3].valid()) {
    r = t[1].get_or(r);
    g = t[2].get_or(g);
    b = t[3].get_or(b);
    a = t[4].get_or(1.0F);
  } else {
    r = t["r"].get_or(r);
    g = t["g"].get_or(g);
    b = t["b"].get_or(b);
    a = t["a"].get_or(1.0F);
  }
  return NormalizeTintChannels(r, g, b, a);
}

void ApplyBurstOpts(const sol::table& opts, BurstParams& p) {
  if (const auto cs = ReadOptionalFiniteFloat(opts, "count_scale")) p.countScale = std::max(0.0F, *cs);
  if (const auto sc = ReadOptionalFiniteFloat(opts, "scale")) p.scale = std::max(0.01F, *sc);
  if (const auto ss = ReadOptionalFiniteFloat(opts, "speed_scale")) p.speedScale = std::max(0.0F, *ss);
  if (const auto ang = ReadOptionalFiniteFloat(opts, "angle")) {
    p.angleRad = *ang;
  } else if (const auto angRad = ReadOptionalFiniteFloat(opts, "angle_rad")) {
    p.angleRad = *angRad;
  }
  if (const sol::object tintObj = opts.get<sol::object>("tint");
      tintObj.valid() && tintObj.get_type() != sol::type::lua_nil) {
    p.tint = ParseTintObject(tintObj, p.tint);
  }
  if (const auto layer = octarine::lua_safe::ReadOptIntegral<int>(opts, "layer"); layer.has_value()) {
    p.layerOverride = *layer;
  }
  if (const auto rad = ReadOptionalFiniteFloat(opts, "radius_override")) {
    p.radiusOverride = *rad;
  }
  if (const auto cnt = ReadOptionalNonNegUint32(opts, "count")) {
    p.explicitCount = *cnt;
  } else if (const auto expCnt = ReadOptionalNonNegUint32(opts, "explicit_count")) {
    p.explicitCount = *expCnt;
  }
  if (const auto clip = octarine::lua_safe::ReadOptIntegral<int>(opts, "clip_id"); clip.has_value()) {
    p.clipId = static_cast<std::uint8_t>(std::clamp(*clip, 0, 255));
  }
  if (const sol::optional<bool> fixed = opts["fixed"]; fixed.has_value()) {
    p.fixedOverride = *fixed ? 1 : 0;
  }
}

void ApplySpawnSpatialOpts(const sol::table& opts, SpawnParams& p) {
  if (const auto ox = ReadOptionalFiniteFloat(opts, "offset_x")) p.offsetX = *ox;
  if (const auto oy = ReadOptionalFiniteFloat(opts, "offset_y")) p.offsetY = *oy;
  if (const auto rot = ReadOptionalFiniteFloat(opts, "rotation")) {
    p.rotation = *rot;
  } else if (const auto ang = ReadOptionalFiniteFloat(opts, "angle")) {
    p.rotation = *ang;
  }
  if (const auto sc = ReadOptionalFiniteFloat(opts, "scale")) p.scale = std::max(0.01F, *sc);
  if (const auto rs = ReadOptionalFiniteFloat(opts, "rate_scale")) p.rateScale = std::max(0.0F, *rs);
  if (const auto inten = ReadOptionalFiniteFloat(opts, "intensity")) p.intensity = std::max(0.0F, *inten);
  if (const auto dur = ReadOptionalFiniteFloat(opts, "duration")) p.durationOverride = *dur;
  if (const auto rad = ReadOptionalFiniteFloat(opts, "radius_override")) p.radiusOverride = *rad;
}

void ApplySpawnOpts(const sol::table& opts, SpawnParams& p) {
  ApplySpawnSpatialOpts(opts, p);
  if (const auto layer = octarine::lua_safe::ReadOptIntegral<int>(opts, "layer"); layer.has_value()) {
    p.layerOverride = *layer;
  }
  if (const sol::object tintObj = opts.get<sol::object>("tint");
      tintObj.valid() && tintObj.get_type() != sol::type::lua_nil) {
    p.tint = ParseTintObject(tintObj, p.tint);
  }
  if (const auto clip = octarine::lua_safe::ReadOptIntegral<int>(opts, "clip_id"); clip.has_value()) {
    p.clipId = static_cast<std::uint8_t>(std::clamp(*clip, 0, 255));
  }
  if (const sol::optional<bool> fixed = opts["fixed"]; fixed.has_value()) {
    p.fixedOverride = *fixed ? 1 : 0;
  }
  p.autoBurst = opts["auto_burst"].get_or(p.autoBurst);
  p.paused = opts["paused"].get_or(p.paused);
  if (const sol::object ownerObj = opts.get<sol::object>("owner");
      ownerObj.valid() && ownerObj.get_type() != sol::type::lua_nil) {
    p.ownerEntityId = ResolveEntityIdArg(ownerObj);
  } else if (const sol::object ownerEnt = opts.get<sol::object>("owner_entity");
             ownerEnt.valid() && ownerEnt.get_type() != sol::type::lua_nil) {
    p.ownerEntityId = ResolveEntityIdArg(ownerEnt);
  }
}

AttractorDesc ParseAttractorOpts(const float x, const float y, const sol::optional<sol::table>& optsOpt) {
  AttractorDesc desc{};
  desc.x = SanitizeFinite(x, 0.0F);
  desc.y = SanitizeFinite(y, 0.0F);
  if (!optsOpt.has_value()) {
    return desc;
  }
  const sol::table& opts = *optsOpt;
  if (const auto s = ReadOptionalFiniteFloat(opts, "strength")) desc.strength = *s;
  if (const auto r = ReadOptionalFiniteFloat(opts, "radius")) desc.radius = *r;
  if (const auto ts = ReadOptionalFiniteFloat(opts, "tangent_strength")) desc.tangentStrength = *ts;
  if (const auto kr = ReadOptionalFiniteFloat(opts, "kill_radius")) desc.killRadius = std::max(0.0F, *kr);
  if (const auto cm = ReadOptionalNonNegUint32(opts, "channel_mask")) desc.channelMask = *cm;
  desc.enabled = opts["enabled"].get_or(desc.enabled);
  return desc;
}

void WatchLoadedPresetPaths(LuaBindingContext& ctx, const ParticleWorld& world, const LoadPresetsResult& res,
                            const std::string_view fallbackPath, const bool sceneScoped) {
#ifndef OCTARINE_SHIPPED
  Registry* reg = ctx.GetRegistry();
  if (reg == nullptr) {
    return;
  }
  auto* hotReload = reg->TryGet<ParticleEffectHotReload>();
  if (hotReload == nullptr) {
    return;
  }
  std::set<std::string> watchedPaths;
  for (const EffectId id : res.effectIds) {
    if (const EffectAuthoringData* auth = world.Effects().GetAuthoring(id);
        auth != nullptr && !auth->sourcePath.empty()) {
      watchedPaths.insert(auth->sourcePath);
    }
  }
  if (watchedPaths.empty() && !fallbackPath.empty()) {
    const AssetManager* assets = TryGetAssets(ctx);
    const std::string resolved = (assets != nullptr && !assets->GetBasePath().empty())
                                     ? assets->GetFullPath(std::string(fallbackPath))
                                     : std::string(fallbackPath);
    if (!resolved.empty()) {
      watchedPaths.insert(resolved);
    }
  }
  for (const std::string& p : watchedPaths) {
    hotReload->WatchFile(p, sceneScoped);
  }
#else
  static_cast<void>(ctx);
  static_cast<void>(world);
  static_cast<void>(res);
  static_cast<void>(fallbackPath);
  static_cast<void>(sceneScoped);
#endif
}

// --- ParticleHandle method dispatch helpers ---

bool HandleIsAlive(const sol::this_state s, const ParticleHandle h) noexcept {
  const auto* w = TryGetWorldFromState(s);
  return w != nullptr && w->IsAlive(h);
}

void HandleSetPos(const sol::this_state s, const ParticleHandle h, const float x, const float y) noexcept {
  if (!std::isfinite(x) || !std::isfinite(y)) {
    return;
  }
  if (auto* w = TryGetWorldFromState(s)) w->SetPos(h, x, y);
}

void HandleSetOffset(const sol::this_state s, const ParticleHandle h, const float ox, const float oy) noexcept {
  if (!std::isfinite(ox) || !std::isfinite(oy)) {
    return;
  }
  if (auto* w = TryGetWorldFromState(s)) w->SetOffset(h, ox, oy);
}

void HandleSetTint(const sol::this_state s, const ParticleHandle h, const sol::object& rOrTbl,
                   const sol::optional<float> g, const sol::optional<float> b, const sol::optional<float> a) {
  auto* w = TryGetWorldFromState(s);
  if (w == nullptr) {
    return;
  }
  if (rOrTbl.get_type() == sol::type::number) {
    w->SetTint(h, NormalizeTintChannels(rOrTbl.as<float>(), g.value_or(1.0F), b.value_or(1.0F), a.value_or(1.0F)));
    return;
  }
  w->SetTint(h, ParseTintObject(rOrTbl));
}

void HandleSetIntensity(const sol::this_state s, const ParticleHandle h, const float intensity) noexcept {
  if (auto* w = TryGetWorldFromState(s)) w->SetIntensity(h, intensity);
}

void HandleSetScale(const sol::this_state s, const ParticleHandle h, const float scale) noexcept {
  if (auto* w = TryGetWorldFromState(s)) w->SetScale(h, scale);
}

void HandleSetRateScale(const sol::this_state s, const ParticleHandle h, const float rateScale) noexcept {
  if (auto* w = TryGetWorldFromState(s)) w->SetRateScale(h, rateScale);
}

void HandleSetRotation(const sol::this_state s, const ParticleHandle h, const float rad) noexcept {
  if (auto* w = TryGetWorldFromState(s)) w->SetRotation(h, rad);
}

void HandleSetAttractor(const sol::this_state s, const ParticleHandle h, const sol::object& attrObj) noexcept {
  if (auto* w = TryGetWorldFromState(s)) w->SetAttractor(h, ResolveAttractorHandleArg(attrObj));
}

void HandleSetAttractorEntity(const sol::this_state s, const ParticleHandle h, const sol::object& entObj) noexcept {
  if (auto* w = TryGetWorldFromState(s)) w->SetAttractorEntity(h, ResolveEntityIdArg(entObj));
}

std::uint32_t HandleBurst(const sol::this_state s, const ParticleHandle h,
                          const sol::optional<float> countScale) noexcept {
  auto* w = TryGetWorldFromState(s);
  const float cs = SanitizeFinite(countScale.value_or(1.0F), 0.0F);
  return (w != nullptr && cs > 0.0F) ? w->BurstFromHandle(h, cs) : 0U;
}

void HandlePause(const sol::this_state s, const ParticleHandle h) noexcept {
  if (auto* w = TryGetWorldFromState(s)) w->Pause(h);
}

void HandleResume(const sol::this_state s, const ParticleHandle h) noexcept {
  if (auto* w = TryGetWorldFromState(s)) w->Resume(h);
}

void HandleStop(const sol::this_state s, const ParticleHandle h) noexcept {
  if (auto* w = TryGetWorldFromState(s)) w->Stop(h);
}

void HandleKill(const sol::this_state s, const ParticleHandle h) noexcept {
  if (auto* w = TryGetWorldFromState(s)) w->Kill(h);
}

void BindParticleHandleUsertype(sol::state& lua) {
  auto isValidFn = [](const ParticleHandle& h) { return h.IsValid(); };
  auto isAliveFn = [](const ParticleHandle& h, const sol::this_state s) { return HandleIsAlive(s, h); };
  auto setPosFn = [](const ParticleHandle& h, const float x, const float y, const sol::this_state s) {
    HandleSetPos(s, h, x, y);
  };
  auto setOffsetFn = [](const ParticleHandle& h, const float ox, const float oy, const sol::this_state s) {
    HandleSetOffset(s, h, ox, oy);
  };
  auto setTintFn = [](const ParticleHandle& h, const sol::object& rOrTbl, const sol::optional<float> g,
                      const sol::optional<float> b, const sol::optional<float> a,
                      const sol::this_state s) { HandleSetTint(s, h, rOrTbl, g, b, a); };
  auto setIntensityFn = [](const ParticleHandle& h, const float v, const sol::this_state s) {
    HandleSetIntensity(s, h, v);
  };
  auto setScaleFn = [](const ParticleHandle& h, const float v, const sol::this_state s) { HandleSetScale(s, h, v); };
  auto setRateScaleFn = [](const ParticleHandle& h, const float v, const sol::this_state s) {
    HandleSetRateScale(s, h, v);
  };
  auto setRotationFn = [](const ParticleHandle& h, const float rad, const sol::this_state s) {
    HandleSetRotation(s, h, rad);
  };
  auto setAttractorFn = [](const ParticleHandle& h, const sol::object& o, const sol::this_state s) {
    HandleSetAttractor(s, h, o);
  };
  auto setAttractorEntityFn = [](const ParticleHandle& h, const sol::object& o, const sol::this_state s) {
    HandleSetAttractorEntity(s, h, o);
  };
  auto burstFn = [](const ParticleHandle& h, const sol::optional<float> scaleOpt, const sol::this_state s) {
    return HandleBurst(s, h, scaleOpt);
  };
  auto pauseFn = [](const ParticleHandle& h, const sol::this_state s) { HandlePause(s, h); };
  auto resumeFn = [](const ParticleHandle& h, const sol::this_state s) { HandleResume(s, h); };
  auto stopFn = [](const ParticleHandle& h, const sol::this_state s) { HandleStop(s, h); };
  auto killFn = [](const ParticleHandle& h, const sol::this_state s) { HandleKill(s, h); };

  lua.new_usertype<ParticleHandle>("particle_handle", sol::no_constructor, "is_valid", isValidFn, "is_alive", isAliveFn,
                                   "set_pos", setPosFn, "set_offset", setOffsetFn, "set_tint", setTintFn,
                                   "set_intensity", setIntensityFn, "set_scale", setScaleFn, "set_rate_scale",
                                   setRateScaleFn, "set_rotation", setRotationFn, "set_attractor", setAttractorFn,
                                   "set_attractor_entity", setAttractorEntityFn, "burst", burstFn, "pause", pauseFn,
                                   "resume", resumeFn, "stop", stopFn, "kill", killFn);

#ifndef OCTARINE_SHIPPED
  LuaSchemaRegistry::RegisterUsertypeMetatables<ParticleHandle>(lua, "particle_handle");
#endif
  LuaSchemaRegistry::RegisterMethodSchema("particle_handle", "is_valid", isValidFn);
  LuaSchemaRegistry::RegisterMethodSchema("particle_handle", "is_alive", isAliveFn);
  LuaSchemaRegistry::RegisterMethodSchema("particle_handle", "set_pos", setPosFn, {"x", "y"});
  LuaSchemaRegistry::RegisterMethodSchema("particle_handle", "set_offset", setOffsetFn, {"offset_x", "offset_y"});
  LuaSchemaRegistry::RegisterMethodSchema("particle_handle", "set_tint", setTintFn, {"r_or_color", "g", "b", "a"});
  LuaSchemaRegistry::RegisterMethodSchema("particle_handle", "set_intensity", setIntensityFn, {"intensity"});
  LuaSchemaRegistry::RegisterMethodSchema("particle_handle", "set_scale", setScaleFn, {"scale"});
  LuaSchemaRegistry::RegisterMethodSchema("particle_handle", "set_rate_scale", setRateScaleFn, {"rate_scale"});
  LuaSchemaRegistry::RegisterMethodSchema("particle_handle", "set_rotation", setRotationFn, {"rotation_rad"});
  LuaSchemaRegistry::RegisterMethodSchema("particle_handle", "set_attractor", setAttractorFn, {"attractor"});
  LuaSchemaRegistry::RegisterMethodSchema("particle_handle", "set_attractor_entity", setAttractorEntityFn, {"entity"});
  LuaSchemaRegistry::RegisterMethodSchema("particle_handle", "burst", burstFn, {"count_scale"});
  LuaSchemaRegistry::RegisterMethodSchema("particle_handle", "pause", pauseFn);
  LuaSchemaRegistry::RegisterMethodSchema("particle_handle", "resume", resumeFn);
  LuaSchemaRegistry::RegisterMethodSchema("particle_handle", "stop", stopFn);
  LuaSchemaRegistry::RegisterMethodSchema("particle_handle", "kill", killFn);

  auto attrValidFn = [](const AttractorHandle& a) { return a.IsValid(); };
  lua.new_usertype<AttractorHandle>("attractor_handle", sol::no_constructor, "is_valid", attrValidFn);
#ifndef OCTARINE_SHIPPED
  LuaSchemaRegistry::RegisterUsertypeMetatables<AttractorHandle>(lua, "attractor_handle");
#endif
  LuaSchemaRegistry::RegisterMethodSchema("attractor_handle", "is_valid", attrValidFn);
}

// --- particles.* module helper functions ---

std::tuple<bool, int, std::string> LuaLoadEffects(LuaBindingContext& ctx, const std::string& path,
                                                  const sol::optional<bool> sceneScoped) {
  ParticleWorld* world = EnsureWorld(ctx);
  if (world == nullptr) {
    return {false, 0, "Registry unavailable"};
  }
  const bool scoped = sceneScoped.value_or(false);
  const LoadPresetsResult res = LoadPresetsFromFile(*world, TryGetAssets(ctx), path, scoped);
  if (res.ok) {
    SyncWorldCaches(ctx, *world);
  }
  WatchLoadedPresetPaths(ctx, *world, res, path, scoped);
  return {res.ok, static_cast<int>(res.loadedCount), res.error};
}

std::tuple<bool, int, std::string> LuaLoadDir(LuaBindingContext& ctx, const std::string& dirPath,
                                              const sol::optional<bool> sceneScoped) {
  ParticleWorld* world = EnsureWorld(ctx);
  if (world == nullptr) {
    return {false, 0, "Registry unavailable"};
  }
  const bool scoped = sceneScoped.value_or(false);
  const LoadPresetsResult res = LoadPresetsFromDir(*world, TryGetAssets(ctx), dirPath, scoped);
  if (res.loadedCount > 0U) {
    SyncWorldCaches(ctx, *world);
  }
  WatchLoadedPresetPaths(ctx, *world, res, {}, scoped);
  return {res.ok, static_cast<int>(res.loadedCount), res.error};
}

std::uint32_t LuaDefineEffect(LuaBindingContext& ctx, const std::string& name, const sol::table& defTable,
                              const sol::optional<bool> sceneScoped) {
  ParticleWorld* world = EnsureWorld(ctx);
  if (world == nullptr) {
    return 0U;
  }
  const EffectId id = DefineEffectFromLuaTable(*world, name, defTable, sceneScoped.value_or(false));
  if (id.IsValid()) {
    SyncWorldCaches(ctx, *world);
  }
  return id.value;
}

std::uint32_t LuaLookupEffectId(LuaBindingContext& ctx, const std::string_view name) noexcept {
  const ParticleWorld* world = TryGetWorld(ctx);
  return (world != nullptr) ? world->Effects().FindEffect(name).value : 0U;
}

std::uint32_t LuaBurst(LuaBindingContext& ctx, const sol::object& idOrName, const float x, const float y,
                       const sol::optional<sol::table>& optsOpt) {
  ParticleWorld* world = EnsureWorld(ctx);
  if (world == nullptr || !std::isfinite(x) || !std::isfinite(y)) {
    return 0U;
  }
  const EffectId id = ResolveEffectIdArg(*world, idOrName);
  if (!id.IsValid()) {
    return 0U;
  }
  BurstParams params{};
  params.x = x;
  params.y = y;
  if (optsOpt.has_value()) {
    ApplyBurstOpts(*optsOpt, params);
  }
  return world->Burst(id, params);
}

std::uint32_t LuaBurstSimple(LuaBindingContext& ctx, const std::uint32_t idVal, const float x, const float y,
                             const sol::optional<float> countScale, const sol::optional<float> scale) {
  ParticleWorld* world = EnsureWorld(ctx);
  if (world == nullptr || idVal == 0U || !std::isfinite(x) || !std::isfinite(y)) {
    return 0U;
  }
  BurstParams params{};
  params.x = x;
  params.y = y;
  params.countScale = std::max(0.0F, SanitizeFinite(countScale.value_or(1.0F), 0.0F));
  params.scale = std::max(0.01F, SanitizeFinite(scale.value_or(1.0F), 1.0F));
  return world->Burst(EffectId{idVal}, params);
}

ParticleHandle LuaSpawn(LuaBindingContext& ctx, const sol::object& idOrName, const float x, const float y,
                        const sol::optional<sol::table>& optsOpt) {
  ParticleWorld* world = EnsureWorld(ctx);
  if (world == nullptr || !std::isfinite(x) || !std::isfinite(y)) {
    return ParticleHandle{};
  }
  const EffectId id = ResolveEffectIdArg(*world, idOrName);
  if (!id.IsValid()) {
    return ParticleHandle{};
  }
  SpawnParams params{};
  params.x = x;
  params.y = y;
  if (optsOpt.has_value()) {
    ApplySpawnOpts(*optsOpt, params);
  }
  return world->Spawn(id, params);
}

ParticleHandle LuaAttach(LuaBindingContext& ctx, const Entity entity, const sol::object& idOrName,
                         const sol::optional<float> offsetX, const sol::optional<float> offsetY) {
  Registry* reg = ctx.GetRegistry();
  ParticleWorld* world = EnsureWorld(ctx);
  if (reg == nullptr || world == nullptr) {
    return ParticleHandle{};
  }
  const EffectId id = ResolveEffectIdArg(*world, idOrName);
  if (!id.IsValid()) {
    return ParticleHandle{};
  }
  const float ox = SanitizeFinite(offsetX.value_or(0.0F), 0.0F);
  const float oy = SanitizeFinite(offsetY.value_or(0.0F), 0.0F);
  return world->Attach(*reg, entity, id, ox, oy);
}

void InstallPresetAndSpawnFunctions(sol::table& tbl, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(
      tbl, "particles", "load_effects",
      [&ctx](const std::string& path, const sol::optional<bool> scoped) { return LuaLoadEffects(ctx, path, scoped); },
      {"path", "scene_scoped"});
  LuaSchemaRegistry::SetFunction(
      tbl, "particles", "load_dir",
      [&ctx](const std::string& dir, const sol::optional<bool> scoped) { return LuaLoadDir(ctx, dir, scoped); },
      {"dir_path", "scene_scoped"});
  LuaSchemaRegistry::SetFunction(
      tbl, "particles", "define",
      [&ctx](const std::string& name, const sol::table& def, const sol::optional<bool> scoped) {
        return LuaDefineEffect(ctx, name, def, scoped);
      },
      {"name", "def_table", "scene_scoped"});
  LuaSchemaRegistry::SetFunction(
      tbl, "particles", "id", [&ctx](const std::string_view name) { return LuaLookupEffectId(ctx, name); }, {"name"});
  LuaSchemaRegistry::SetFunction(
      tbl, "particles", "burst",
      [&ctx](const sol::object& idOrName, const float x, const float y, const sol::optional<sol::table>& opts) {
        return LuaBurst(ctx, idOrName, x, y, opts);
      },
      {"id_or_name", "x", "y", "opts"});
  LuaSchemaRegistry::SetFunction(
      tbl, "particles", "burst_simple",
      [&ctx](const std::uint32_t idVal, const float x, const float y, const sol::optional<float> countScale,
             const sol::optional<float> scale) { return LuaBurstSimple(ctx, idVal, x, y, countScale, scale); },
      {"id", "x", "y", "count_scale", "scale"});
  LuaSchemaRegistry::SetFunction(
      tbl, "particles", "spawn",
      [&ctx](const sol::object& idOrName, const float x, const float y, const sol::optional<sol::table>& opts) {
        return LuaSpawn(ctx, idOrName, x, y, opts);
      },
      {"id_or_name", "x", "y", "opts"}, "particle_handle");
  LuaSchemaRegistry::SetFunction(
      tbl, "particles", "attach",
      [&ctx](const Entity entity, const sol::object& idOrName, const sol::optional<float> ox,
             const sol::optional<float> oy) { return LuaAttach(ctx, entity, idOrName, ox, oy); },
      {"entity", "id_or_name", "offset_x", "offset_y"}, "particle_handle");
}

AttractorHandle LuaAddAttractor(LuaBindingContext& ctx, const float x, const float y,
                                const sol::optional<sol::table>& optsOpt) {
  ParticleWorld* world = EnsureWorld(ctx);
  return (world != nullptr) ? world->AddAttractor(ParseAttractorOpts(x, y, optsOpt)) : AttractorHandle{};
}

bool LuaUpdateAttractor(LuaBindingContext& ctx, const sol::object& handleObj, const float x, const float y,
                        const sol::optional<sol::table>& optsOpt) {
  ParticleWorld* world = TryGetWorld(ctx);
  return (world != nullptr) &&
         world->UpdateAttractor(ResolveAttractorHandleArg(handleObj), ParseAttractorOpts(x, y, optsOpt));
}

bool LuaRemoveAttractor(LuaBindingContext& ctx, const sol::object& handleObj) noexcept {
  ParticleWorld* world = TryGetWorld(ctx);
  return (world != nullptr) && world->RemoveAttractor(ResolveAttractorHandleArg(handleObj));
}

void LuaSetReducedFlash(LuaBindingContext& ctx, const bool enabled) {
  if (ParticleWorld* world = EnsureWorld(ctx)) world->SetReducedFlash(enabled);
}

void LuaSetBudgetScale(LuaBindingContext& ctx, const float scale) {
  if (ParticleWorld* world = EnsureWorld(ctx)) world->SetBudgetScale(scale);
}

void LuaSetQualityTier(LuaBindingContext& ctx, const int tier) {
  if (ParticleWorld* world = EnsureWorld(ctx)) {
    world->SetQualityTier(static_cast<std::uint8_t>(std::clamp(tier, 0, 3)));
  }
}

void LuaSetMaxActive(LuaBindingContext& ctx, const int maxParticles) {
  if (ParticleWorld* world = EnsureWorld(ctx); world != nullptr && maxParticles > 0) {
    world->SetMaxActive(static_cast<std::uint32_t>(maxParticles));
  }
}

std::uint32_t LuaActiveCount(LuaBindingContext& ctx) noexcept {
  const ParticleWorld* world = TryGetWorld(ctx);
  return (world != nullptr) ? world->ActiveParticleCount() : 0U;
}

std::uint32_t LuaEmitterCount(LuaBindingContext& ctx) noexcept {
  const ParticleWorld* world = TryGetWorld(ctx);
  return (world != nullptr) ? world->ActiveEmitterCount() : 0U;
}

std::uint32_t LuaCapacity(LuaBindingContext& ctx) noexcept {
  const ParticleWorld* world = TryGetWorld(ctx);
  return (world != nullptr) ? world->Capacity() : 0U;
}

void LuaClearActive(LuaBindingContext& ctx) noexcept {
  if (ParticleWorld* world = TryGetWorld(ctx)) world->ClearActive();
}

void LuaSetSeed(LuaBindingContext& ctx, const std::uint32_t seed) {
  if (ParticleWorld* world = EnsureWorld(ctx)) world->SetSeed(seed);
}

void InstallPolicyAndAttractorFunctions(sol::table& tbl, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(
      tbl, "particles", "add_attractor",
      [&ctx](const float x, const float y, const sol::optional<sol::table>& opts) {
        return LuaAddAttractor(ctx, x, y, opts);
      },
      {"x", "y", "opts"}, "attractor_handle");
  LuaSchemaRegistry::SetFunction(
      tbl, "particles", "update_attractor",
      [&ctx](const sol::object& handle, const float x, const float y, const sol::optional<sol::table>& opts) {
        return LuaUpdateAttractor(ctx, handle, x, y, opts);
      },
      {"handle", "x", "y", "opts"});
  LuaSchemaRegistry::SetFunction(tbl, "particles", "remove_attractor",
                                 [&ctx](const sol::object& handle) { return LuaRemoveAttractor(ctx, handle); },
                                 {"handle"});
  LuaSchemaRegistry::SetFunction(tbl, "particles", "set_reduced_flash",
                                 [&ctx](const bool enabled) { LuaSetReducedFlash(ctx, enabled); }, {"enabled"});
  LuaSchemaRegistry::SetFunction(tbl, "particles", "set_budget_scale",
                                 [&ctx](const float scale) { LuaSetBudgetScale(ctx, scale); }, {"scale"});
  LuaSchemaRegistry::SetFunction(tbl, "particles", "set_quality_tier",
                                 [&ctx](const int tier) { LuaSetQualityTier(ctx, tier); }, {"tier"});
  LuaSchemaRegistry::SetFunction(tbl, "particles", "set_max_active",
                                 [&ctx](const int maxP) { LuaSetMaxActive(ctx, maxP); }, {"max_particles"});
  LuaSchemaRegistry::SetFunction(tbl, "particles", "active_count", [&ctx]() { return LuaActiveCount(ctx); });
  LuaSchemaRegistry::SetFunction(tbl, "particles", "emitter_count", [&ctx]() { return LuaEmitterCount(ctx); });
  LuaSchemaRegistry::SetFunction(tbl, "particles", "capacity", [&ctx]() { return LuaCapacity(ctx); });
  LuaSchemaRegistry::SetFunction(tbl, "particles", "clear", [&ctx]() { LuaClearActive(ctx); });
  LuaSchemaRegistry::SetFunction(tbl, "particles", "set_seed",
                                 [&ctx](const std::uint32_t seed) { LuaSetSeed(ctx, seed); }, {"seed"});
}

}  // namespace

ParticleEmitterAttachment LuaBinding<ParticleEmitterAttachment>::fromLua(const sol::object& data) {
  const auto t = data.as<sol::table>();
  using namespace LuaComponentHelpers;

  ParticleEmitterAttachment att{};
  const int rawId = SafeGetOptionalValue<int>(t, "effect_id", 0);
  if (rawId > 0) {
    att.effectId = EffectId{static_cast<std::uint32_t>(rawId)};
  } else if (const sol::optional<std::string> effectName = t["effect"];
             effectName.has_value() && !effectName->empty()) {
    if (LuaBindingContext* ctx = TryGetParticlesCtx(data.lua_state())) {
      if (const ParticleWorld* world = TryGetWorld(*ctx)) {
        att.effectId = world->Effects().FindEffect(*effectName);
      }
    }
  }

  att.offsetX = SafeGetOptionalValue<float>(t, "offset_x", 0.0F);
  att.offsetY = SafeGetOptionalValue<float>(t, "offset_y", 0.0F);
  att.SetEnabled(SafeGetOptionalValue<bool>(t, "enabled", true));
  att.SetAutoPlay(SafeGetOptionalValue<bool>(t, "auto_play", true));
  att.SetStopOnDestroy(SafeGetOptionalValue<bool>(t, "stop_on_destroy", false));
  return att;
}

void LuaBinding<ParticleEmitterAttachment>::bindUsertype(sol::state& lua) {
  BindParticleHandleUsertype(lua);
  lua.new_usertype<ParticleEmitterAttachment>(
      kUsertypeName, sol::no_constructor, "effect_id",
      sol::property([](const ParticleEmitterAttachment& c) -> std::uint32_t { return c.effectId.value; },
                    [](ParticleEmitterAttachment& c, const std::uint32_t id) { c.effectId.value = id; }),
      "effect",
      sol::property(
          [](const ParticleEmitterAttachment& c, const sol::this_state s) -> std::string {
            if (!c.effectId.IsValid()) {
              return {};
            }
            if (const ParticleWorld* world = TryGetWorldFromState(s)) {
              return std::string(world->Effects().EffectName(c.effectId));
            }
            return {};
          },
          [](ParticleEmitterAttachment& c, const std::string_view name, const sol::this_state s) {
            if (const ParticleWorld* world = TryGetWorldFromState(s)) {
              c.effectId = world->Effects().FindEffect(name);
            }
          }),
      "offset_x", &ParticleEmitterAttachment::offsetX, "offset_y", &ParticleEmitterAttachment::offsetY, "enabled",
      sol::property(&ParticleEmitterAttachment::Enabled, &ParticleEmitterAttachment::SetEnabled), "auto_play",
      sol::property(&ParticleEmitterAttachment::AutoPlay, &ParticleEmitterAttachment::SetAutoPlay), "stop_on_destroy",
      sol::property(&ParticleEmitterAttachment::StopOnDestroy, &ParticleEmitterAttachment::SetStopOnDestroy), "handle",
      sol::readonly(&ParticleEmitterAttachment::handle));
}

void LuaModuleBinding<ParticlesModule>::install(sol::state& lua, LuaBindingContext& ctx) {
  lua_State* L = lua.lua_state();
  lua_pushlightuserdata(L, static_cast<void*>(&ctx));
  lua_setfield(L, LUA_REGISTRYINDEX, kParticlesCtxRegistryKey);

  sol::table tbl = lua.create_table();
  InstallPresetAndSpawnFunctions(tbl, ctx);
  InstallPolicyAndAttractorFunctions(tbl, ctx);
  lua["particles"] = tbl;
}
