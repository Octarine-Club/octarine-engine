#include "Lua/Modules/RegisterAllModules.h"

#include <array>

#include "Lua/Bindings/ParticleEmitterLuaBinding.h"
#include "Lua/Modules/AssetsModuleLuaBinding.h"
#include "Lua/Modules/AudioModuleLuaBinding.h"
#include "Lua/Modules/CameraAndReplayLuaBinding.h"
#include "Lua/Modules/DevModuleLuaBinding.h"
#include "Lua/Modules/EntityModuleLuaBinding.h"
#include "Lua/Modules/GameModuleLuaBinding.h"
#include "Lua/Modules/IoModuleLuaBinding.h"
#include "Lua/Modules/LogModuleLuaBinding.h"
#include "Lua/Modules/LuaModule.h"
#include "Lua/Modules/MaterialsModuleLuaBinding.h"
#include "Lua/Modules/SceneModuleLuaBinding.h"
#include "Lua/Modules/StorageModuleLuaBinding.h"
#include "Lua/Modules/TilemapModuleLuaBinding.h"
#include "Lua/Modules/UIModuleLuaBinding.h"

namespace {
constexpr std::array<LuaModuleDescriptor, 14> kLuaModuleStorage = {{
    {"Log", &LuaModuleBinding<LogModule>::install},
    {"Io", &LuaModuleBinding<IoModule>::install},
    {"Assets", &LuaModuleBinding<AssetsModule>::install},
    {"Audio", &LuaModuleBinding<AudioModule>::install},
    {"Entity", &LuaModuleBinding<EntityModule>::install},
    {"Scene", &LuaModuleBinding<SceneModule>::install},
    {"Game", &LuaModuleBinding<GameModule>::install},
    {"UI", &LuaModuleBinding<UIModule>::install},
    {"Storage", &LuaModuleBinding<StorageModule>::install},
    {"Tilemap", &LuaModuleBinding<TilemapModule>::install},
    {"Materials", &LuaModuleBinding<MaterialsModule>::install},
    {"Particles", &LuaModuleBinding<ParticlesModule>::install},
    {"CameraAndReplay", &LuaModuleBinding<CameraAndReplayModule>::install},
    {"Dev", &LuaModuleBinding<DevModule>::install},
}};
}  // namespace

constinit const std::span<const LuaModuleDescriptor> kLuaModules{kLuaModuleStorage};

void RegisterAllLuaModules(sol::state& lua, LuaBindingContext& ctx) {
  for (const auto& m : kLuaModules) m.install(lua, ctx);
}
