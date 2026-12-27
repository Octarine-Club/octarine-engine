#include "Debug/Panels/ParticleStudioStorage.h"

#ifndef OCTARINE_SHIPPED

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "General/FileSandbox.h"
#include "General/Logger.h"
#include "General/Utf8Path.h"
#include "Lua/HotReload/ParticleEffectHotReload.h"
#include "Lua/Particles/ParticlePresetLoader.h"
#include "Systems/Particles/ParticleEffectDef.h"
#include "Systems/Particles/ParticleWorld.h"

namespace octarine::debug {

namespace {

[[nodiscard]] bool HasTraversalSegment(const std::filesystem::path& p) {
  return std::ranges::any_of(p, [](const std::filesystem::path& part) { return part == ".."; });
}

[[nodiscard]] std::string NormalizeComparePath(const std::string_view rawPath) {
  if (rawPath.empty()) {
    return {};
  }
  const std::filesystem::path fsPath = octarine::Utf8Path(rawPath);
  std::error_code ec;
  const std::filesystem::path canonical = std::filesystem::weakly_canonical(fsPath, ec);
  if (!ec) {
    return octarine::PathToGenericUtf8(canonical.lexically_normal());
  }
  return octarine::PathToGenericUtf8(fsPath.lexically_normal());
}

[[nodiscard]] std::string ValidateSaveTargetPath(const std::string_view targetSourcePath,
                                                 const std::string_view sandboxRoot, std::string& outError) {
  if (targetSourcePath.empty() || targetSourcePath.find('\0') != std::string_view::npos) {
    outError = "Target source path is empty or invalid";
    return {};
  }
  const std::filesystem::path targetPath = octarine::Utf8Path(targetSourcePath);
  if (HasTraversalSegment(targetPath)) {
    outError = "Target source path rejected: directory traversal ('..') is not allowed";
    return {};
  }
  if (sandboxRoot.empty()) {
    return octarine::PathToUtf8(targetPath.lexically_normal());
  }
  if (!targetPath.is_absolute()) {
    const std::string resolved = file_sandbox::Resolve(std::string(sandboxRoot), std::string(targetSourcePath));
    if (resolved.empty()) {
      outError = "Target source path rejected: escapes project root";
    }
    return resolved;
  }
  std::error_code ec;
  const std::filesystem::path rootNorm =
      std::filesystem::weakly_canonical(octarine::Utf8Path(sandboxRoot), ec).lexically_normal();
  const std::filesystem::path targetNorm = std::filesystem::weakly_canonical(targetPath, ec).lexically_normal();
  const std::filesystem::path rel = targetNorm.lexically_relative(rootNorm);
  if (rel.empty() || HasTraversalSegment(rel)) {
    outError = "Target source path rejected: path escapes project root";
    return {};
  }
  return octarine::PathToUtf8(targetNorm);
}

[[nodiscard]] std::vector<octarine::particles::EffectId> CollectMatchingEffects(
    const octarine::particles::ParticleEffectRegistry& effects, const std::string_view normalizedTarget) {
  std::vector<octarine::particles::EffectId> matchingIds;
  const std::uint32_t total = effects.EffectCount();
  for (std::uint32_t idx = 1U; idx <= total; ++idx) {
    const octarine::particles::EffectId id{idx};
    const auto* def = effects.GetEffect(id);
    const auto* auth = effects.GetAuthoring(id);
    if (def == nullptr || auth == nullptr || auth->sourcePath.empty()) {
      continue;
    }
    if (NormalizeComparePath(auth->sourcePath) == normalizedTarget) {
      matchingIds.push_back(id);
    }
  }
  return matchingIds;
}

void ClearDirtyFlags(octarine::particles::ParticleEffectRegistry& effects,
                     const std::vector<octarine::particles::EffectId>& ids) noexcept {
  for (const octarine::particles::EffectId id : ids) {
    if (auto* auth = effects.GetAuthoringMutable(id)) {
      auth->dirty = false;
    }
  }
}

}  // namespace

SaveParticleFileResult SaveParticleEffectsToFile(octarine::particles::ParticleWorld& world,
                                                 const std::string_view targetSourcePath,
                                                 octarine::particles::ParticleEffectHotReload* hotReload,
                                                 const std::string_view sandboxRoot) {
  std::string err;
  const std::string validatedTarget = ValidateSaveTargetPath(targetSourcePath, sandboxRoot, err);
  if (validatedTarget.empty()) {
    return {false, 0U, err};
  }

  const std::string normalizedTarget = NormalizeComparePath(validatedTarget);
  const auto matchingIds = CollectMatchingEffects(world.Effects(), normalizedTarget);
  if (matchingIds.empty()) {
    return {false, 0U, "No particle effects are associated with target source path"};
  }

  const std::string luaPayload = octarine::particles::SerializeEffectsToLua(world.Effects(), matchingIds);
  if (!file_sandbox::WriteFileAtomic(validatedTarget, luaPayload)) {
    return {false, 0U, "Failed to write particle preset file atomically: " + validatedTarget};
  }

  if (hotReload != nullptr) {
    hotReload->SuppressNextReload(validatedTarget);
  }

  ClearDirtyFlags(world.Effects(), matchingIds);
  Logger::Info("Particle Studio: saved " + std::to_string(matchingIds.size()) + " effect(s) to " + validatedTarget);
  return {true, static_cast<std::uint32_t>(matchingIds.size()), {}};
}

}  // namespace octarine::debug

#endif  // OCTARINE_SHIPPED
