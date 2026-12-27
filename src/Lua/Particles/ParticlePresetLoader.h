#pragma once

#include <cstdint>
#include <sol/sol.hpp>
#include <string>
#include <string_view>
#include <vector>

#include "Systems/Particles/ParticleEffectDef.h"
#include "Systems/Particles/ParticleTypes.h"

class AssetManager;

namespace octarine::particles {

inline constexpr std::string_view kParticlePresetsIndexFilename = "particle_presets.index";

class ParticleWorld;

struct LoadPresetsResult {
  bool ok = false;
  std::uint32_t loadedCount = 0;
  std::vector<EffectId> effectIds{};
  std::string error{};
};

LoadPresetsResult LoadPresetsFromBuffer(ParticleWorld& world, std::string_view sourceName, std::string_view text,
                                        std::string_view sourcePath = {}, bool sceneScoped = false);

LoadPresetsResult LoadPresetsFromFile(ParticleWorld& world, const AssetManager* assets, std::string_view relOrAbsPath,
                                      bool sceneScoped = false);

LoadPresetsResult LoadPresetsFromDir(ParticleWorld& world, const AssetManager* assets, std::string_view dirPath,
                                     bool sceneScoped = false);

EffectId DefineEffectFromLuaTable(ParticleWorld& world, std::string_view name, const sol::table& defTable,
                                  bool sceneScoped = false, std::string* outError = nullptr);

std::string SerializeEffectToLua(const ParticleEffectRegistry& registry, EffectId id);

std::string SerializeEffectsToLua(const ParticleEffectRegistry& registry, const std::vector<EffectId>& ids);

}  // namespace octarine::particles
