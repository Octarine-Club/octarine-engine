#pragma once

#include "Lua/Modules/LuaModule.h"

struct MaterialsModule {};

template <>
struct LuaModuleBinding<MaterialsModule> {
  static void install(sol::state& lua, LuaBindingContext& ctx);
};
