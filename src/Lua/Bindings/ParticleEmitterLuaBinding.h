#pragma once

#include <sol/sol.hpp>

#include "Components/ParticleEmitterAttachment.h"
#include "Lua/Bindings/LuaBinding.h"
#include "Lua/Modules/LuaModule.h"

template <>
struct LuaBinding<octarine::particles::ParticleEmitterAttachment> {
  static constexpr const char* kLuaKey = "particle_emitter";
  static constexpr const char* kUsertypeName = "particle_emitter_attachment";

  static octarine::particles::ParticleEmitterAttachment fromLua(const sol::object& data);
  static void bindUsertype(sol::state& lua);
};

struct ParticlesModule {};

template <>
struct LuaModuleBinding<ParticlesModule> {
  static void install(sol::state& lua, LuaBindingContext& ctx);
};
