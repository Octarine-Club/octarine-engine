#pragma once

#include "Lua/Modules/LuaModule.h"

struct CameraAndReplayModule {};

template <>
struct LuaModuleBinding<CameraAndReplayModule> {
  static void install(sol::state& lua, LuaBindingContext& ctx);
};
