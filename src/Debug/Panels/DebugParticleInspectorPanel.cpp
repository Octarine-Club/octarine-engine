#include "Debug/Panels/DebugParticleInspectorPanel.h"

#if defined(OCTARINE_WITH_IMGUI) && !defined(OCTARINE_SHIPPED)

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "AssetManager/AssetManager.h"
#include "Components/CameraComponents.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/PositionComponent.h"
#include "Components/ViewportInfo.h"
#include "Debug/DebugMenuRegistry.h"
#include "Debug/Panels/ParticleStudioStorage.h"
#include "Debug/Panels/ParticleStudioWidgets.h"
#include "ECS/Registry.h"
#include "Game/EngineContext.h"
#include "Game/EngineOptions.h"
#include "Game/GameConfig.h"
#include "General/ThreadPool.h"
#include "General/Utf8Path.h"
#include "Lua/HotReload/ParticleEffectHotReload.h"
#include "Lua/Particles/ParticlePresetLoader.h"
#include "Renderer/MaterialRegistry.h"
#include "Renderer/RenderQueue.h"
#include "Systems/Particles/ParticleEffectDef.h"
#include "Systems/Particles/ParticleTypes.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/Particles/ParticleWorldRender.h"
#include "Systems/Particles/ParticleWorldSim.h"
#include "imgui.h"
#include "imgui_stdlib.h"

namespace octarine::debug {

namespace {

constexpr const char* kPanelId = "engine.particle_inspector";
constexpr float kStepDt = 1.0F / 60.0F;
constexpr float kRadToDeg = 57.2957795F;
constexpr float kDegToRad = 0.0174532925F;
constexpr SDL_FColor kWhiteColor{1.0F, 1.0F, 1.0F, 1.0F};

enum class PreviewOriginMode : std::uint8_t {
  ViewportCenter = 0U,
  WorldClick = 1U,
  SelectedEntity = 2U,
};

struct LayerPreviewMasks {
  std::uint8_t soloMask = 0U;
  std::uint8_t muteMask = 0U;
};

struct ParticleStudioState {
  std::unordered_map<std::uint32_t, LayerPreviewMasks> layerMasksByEffect{};
  std::string searchFilter{};
  std::string statusMessage{};
  std::string newEffectName{"new_effect"};
  std::string newEffectPath{"vfx/custom.particles.lua"};
  std::array<float, octarine::particles::kMaxLayersPerEffect> previewEmitAcc{};
  octarine::particles::ParticleHandle previewHandle{};
  Entity targetEntity{kInvalidEntityID};
  octarine::particles::EffectId selectedEffectId{};
  std::uint32_t selectedLayerIdx = 0U;
  float timeScale = 1.0F;
  float loopInterval = 1.0F;
  float loopTimer = 0.0F;
  float previewElapsed = 0.0F;
  float worldOriginX = 640.0F;
  float worldOriginY = 360.0F;
  PreviewOriginMode originMode = PreviewOriginMode::ViewportCenter;
  bool worldOriginInitialized = false;
  bool loopEnabled = false;
  bool previewPaused = false;
  bool pendingStep = false;
  bool pendingBurst = false;
  bool drawGizmos = true;
  bool statusIsError = false;
  bool wasOpen = false;
  bool openNewEffectPopup = false;
};

[[nodiscard]] ParticleStudioState& EnsureStudioState(Registry& registry) {
  if (auto* existing = registry.TryGet<ParticleStudioState>()) {
    return *existing;
  }
  return registry.Set<ParticleStudioState>(ParticleStudioState{});
}

[[nodiscard]] AssetManager* ResolveAssetManager(Registry& registry) noexcept {
  if (auto* direct = registry.TryGet<AssetManager>()) {
    return direct;
  }
  if (const auto* ectx = registry.TryGet<EngineContext>()) {
    return ectx->assets;
  }
  return nullptr;
}

[[nodiscard]] MaterialRegistry* ResolveMaterialRegistry(Registry& registry) noexcept {
  if (auto* direct = registry.TryGet<MaterialRegistry>()) {
    return direct;
  }
  if (const auto* ectx = registry.TryGet<EngineContext>()) {
    return ectx->materials;
  }
  return nullptr;
}

[[nodiscard]] bool ContainsCaseInsensitive(const std::string_view haystack, const std::string_view needle) noexcept {
  if (needle.empty()) {
    return true;
  }
  const auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(), [](char a, char b) {
    return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
  });
  return it != haystack.end();
}

[[nodiscard]] std::string NormalizePathKey(const std::string_view rawPath) {
  if (rawPath.empty()) {
    return {};
  }
  const std::filesystem::path p = octarine::Utf8Path(rawPath);
  std::error_code ec;
  const std::filesystem::path canon = std::filesystem::weakly_canonical(p, ec);
  return ec ? octarine::PathToGenericUtf8(p.lexically_normal()) : octarine::PathToGenericUtf8(canon.lexically_normal());
}

[[nodiscard]] octarine::Rect ResolveCameraRect(const Registry& registry, const ViewportInfo* vp) noexcept {
  if (const auto* cam = registry.TryGet<CameraComponent>()) {
    if (cam->viewport.w > 0.0F && cam->viewport.h > 0.0F) {
      return cam->viewport;
    }
  }
  if (const auto* cfg = registry.TryGet<GameConfig>()) {
    if (cfg->windowWidth > 0 && cfg->windowHeight > 0) {
      return octarine::Rect{0.0F, 0.0F, static_cast<float>(cfg->windowWidth), static_cast<float>(cfg->windowHeight)};
    }
  }
  if (vp != nullptr && vp->width > 0.0F && vp->height > 0.0F) {
    return octarine::Rect{0.0F, 0.0F, vp->width, vp->height};
  }
  return octarine::Rect{0.0F, 0.0F, 1280.0F, 720.0F};
}

[[nodiscard]] ImVec2 WorldToScreen(const float wx, const float wy, const octarine::Rect& camView,
                                   const ViewportInfo& vp) noexcept {
  if (camView.w <= 0.0F || camView.h <= 0.0F) {
    return {wx, wy};
  }
  const float sx = vp.x + ((wx - camView.x) * (vp.width / camView.w));
  const float sy = vp.y + ((wy - camView.y) * (vp.height / camView.h));
  return {sx, sy};
}

void ResolveViewportCenter(const Registry& registry, float& outX, float& outY) noexcept {
  const octarine::Rect cam = ResolveCameraRect(registry, registry.TryGet<ViewportInfo>());
  outX = cam.x + (cam.w * 0.5F);
  outY = cam.y + (cam.h * 0.5F);
}

[[nodiscard]] bool TryResolveEntityPos(const Registry& registry, const Entity entity, float& outX,
                                       float& outY) noexcept {
  if (entity.id == kInvalidEntityID || !registry.IsAlive(entity)) {
    return false;
  }
  if (const auto* gt = registry.TryGetComponentPtr<GlobalTransformComponent>(entity)) {
    outX = gt->position.x + gt->pivot.x;
    outY = gt->position.y + gt->pivot.y;
    return true;
  }
  if (const auto* pos = registry.TryGetComponentPtr<PositionComponent>(entity)) {
    outX = pos->value.x;
    outY = pos->value.y;
    return true;
  }
  return false;
}

void ResolvePreviewOrigin(const Registry& registry, ParticleStudioState& state, float& outX, float& outY) noexcept {
  if (state.originMode == PreviewOriginMode::WorldClick) {
    if (!state.worldOriginInitialized) {
      ResolveViewportCenter(registry, state.worldOriginX, state.worldOriginY);
      state.worldOriginInitialized = true;
    }
    outX = state.worldOriginX;
    outY = state.worldOriginY;
    return;
  }
  if (state.originMode == PreviewOriginMode::SelectedEntity) {
    if (TryResolveEntityPos(registry, state.targetEntity, outX, outY)) {
      return;
    }
    if (const auto* debugReg = registry.TryGet<DebugMenuRegistry>()) {
      if (TryResolveEntityPos(registry, debugReg->GetSelectedEntity(), outX, outY)) {
        return;
      }
    }
  }
  ResolveViewportCenter(registry, outX, outY);
}

[[nodiscard]] LayerPreviewMasks& GetLayerMasks(ParticleStudioState& state,
                                               const octarine::particles::EffectId effectId) {
  return state.layerMasksByEffect[effectId.value];
}

[[nodiscard]] std::uint8_t ResolveActiveLayerMask(const ParticleStudioState& state,
                                                  const octarine::particles::EffectId effectId,
                                                  const std::uint32_t layerCount) noexcept {
  const auto it = state.layerMasksByEffect.find(effectId.value);
  const std::uint8_t solo = (it != state.layerMasksByEffect.end()) ? it->second.soloMask : 0U;
  const std::uint8_t mute = (it != state.layerMasksByEffect.end()) ? it->second.muteMask : 0U;
  return ComputeParticlePreviewLayerMask(static_cast<std::uint8_t>(layerCount), solo, mute);
}

void ClearStudioPreview(octarine::particles::ParticleWorld& world, ParticleStudioState& state) noexcept {
  if (state.previewHandle.IsValid()) {
    world.Kill(state.previewHandle);
    state.previewHandle = octarine::particles::ParticleHandle{};
  }
  state.previewEmitAcc.fill(0.0F);
  state.previewElapsed = 0.0F;
  state.loopTimer = 0.0F;
  state.pendingBurst = false;
  state.pendingStep = false;
  world.SetStudioPreviewClockOverride(0.0F, false);
}

void CleanupStudioPreviewOnClose(Registry& registry, ParticleStudioState& state) noexcept {
  if (auto* world = registry.TryGet<octarine::particles::ParticleWorld>()) {
    ClearStudioPreview(*world, state);
  }
  state.wasOpen = false;
}

[[nodiscard]] std::uint16_t EnsureStudioPreviewEmitterSlot(octarine::particles::ParticleWorld& world,
                                                           ParticleStudioState& state,
                                                           const octarine::particles::EffectId effectId,
                                                           const float originX, const float originY) noexcept {
  if (state.previewHandle.IsValid() && world.IsAlive(state.previewHandle)) {
    const auto slotIdx = static_cast<std::uint16_t>(state.previewHandle.SlotIndex());
    if (world.Emitters()[slotIdx].effectId == effectId) {
      world.SetPos(state.previewHandle, originX, originY);
      return slotIdx;
    }
    world.Kill(state.previewHandle);
    state.previewHandle = octarine::particles::ParticleHandle{};
  }

  octarine::particles::SpawnParams sp{};
  sp.x = originX;
  sp.y = originY;
  sp.autoBurst = false;
  sp.paused = true;
  sp.studioPreview = true;
  state.previewHandle = world.Spawn(effectId, sp);
  state.previewEmitAcc.fill(0.0F);
  state.previewElapsed = 0.0F;
  if (!state.previewHandle.IsValid()) {
    return octarine::particles::ParticleWorld::kInvalidEmitter;
  }
  return static_cast<std::uint16_t>(state.previewHandle.SlotIndex());
}

[[nodiscard]] std::uint32_t ComputeBurstEmitCount(const std::uint32_t baseCount, const float scaleFactor) noexcept {
  if (baseCount == 0U || scaleFactor <= 0.0F) {
    return 0U;
  }
  const float scaled = static_cast<float>(baseCount) * scaleFactor;
  if (scaled < 1.0F) {
    return 1U;
  }
  return static_cast<std::uint32_t>(std::lround(scaled));
}

void EmitStudioBurst(octarine::particles::ParticleWorld& world, ParticleStudioState& state, const float originX,
                     const float originY) noexcept {
  const auto* effect = world.Effects().GetEffect(state.selectedEffectId);
  if (effect == nullptr || effect->layerCount == 0U) {
    return;
  }
  const std::uint16_t slotIdx = EnsureStudioPreviewEmitterSlot(world, state, state.selectedEffectId, originX, originY);
  if (slotIdx == octarine::particles::ParticleWorld::kInvalidEmitter) {
    return;
  }

  const std::uint8_t activeMask = ResolveActiveLayerMask(state, state.selectedEffectId, effect->layerCount);
  const float budget = world.BudgetScale();
  const bool reducedFlash = world.ReducedFlash();

  for (std::uint32_t l = 0U; l < effect->layerCount; ++l) {
    if ((activeMask & static_cast<std::uint8_t>(1U << l)) == 0U) {
      continue;
    }
    const auto& layer = effect->layers[l];
    if (layer.burstCount == 0U) {
      continue;
    }
    const float rfScale = reducedFlash ? layer.reducedFlash.countScale : 1.0F;
    const std::uint32_t count = ComputeBurstEmitCount(layer.burstCount, budget * rfScale);
    static_cast<void>(world.EmitLayerParticles(state.selectedEffectId, *effect, static_cast<std::uint16_t>(l), slotIdx,
                                               originX, originY, 0.0F, 1.0F, -1.0F, kWhiteColor, -1, 0U, -1, true,
                                               count));
  }
}

void AdvanceStudioContinuousLayer(octarine::particles::ParticleWorld& world, ParticleStudioState& state,
                                  const octarine::particles::ParticleEffectDef& effect, const std::uint32_t layerIdx,
                                  const std::uint16_t slotIdx, const float originX, const float originY,
                                  const float studioDt) noexcept {
  const auto& layer = effect.layers[layerIdx];
  if (!layer.enabled || layer.emissionRate <= 0.0F || state.previewElapsed < layer.startDelay) {
    return;
  }
  if (layer.duration > 0.0F && !layer.looping && (state.previewElapsed - layer.startDelay) >= layer.duration) {
    return;
  }
  const float rfScale = world.ReducedFlash() ? layer.reducedFlash.countScale : 1.0F;
  const float rate = layer.emissionRate * world.BudgetScale() * rfScale;
  if (rate <= 0.0F) {
    return;
  }
  state.previewEmitAcc[layerIdx] += rate * studioDt;
  const auto toEmit = static_cast<std::uint32_t>(state.previewEmitAcc[layerIdx]);
  if (toEmit > 0U) {
    state.previewEmitAcc[layerIdx] -= static_cast<float>(toEmit);
    static_cast<void>(world.EmitLayerParticles(state.selectedEffectId, effect, static_cast<std::uint16_t>(layerIdx),
                                               slotIdx, originX, originY, 0.0F, 1.0F, -1.0F, kWhiteColor, -1, 0U, -1,
                                               true, toEmit));
  }
}

void AdvanceStudioEmission(octarine::particles::ParticleWorld& world, ParticleStudioState& state, const float originX,
                           const float originY, const float studioDt) noexcept {
  const auto* effect = world.Effects().GetEffect(state.selectedEffectId);
  if (effect == nullptr || effect->layerCount == 0U) {
    return;
  }
  if (state.loopEnabled) {
    state.loopTimer += studioDt;
    if (state.loopTimer >= std::max(0.05F, state.loopInterval)) {
      state.loopTimer = 0.0F;
      EmitStudioBurst(world, state, originX, originY);
    }
  }
  if (!state.previewHandle.IsValid() || !world.IsAlive(state.previewHandle)) {
    return;
  }
  const std::uint16_t slotIdx = EnsureStudioPreviewEmitterSlot(world, state, state.selectedEffectId, originX, originY);
  if (slotIdx == octarine::particles::ParticleWorld::kInvalidEmitter) {
    return;
  }
  state.previewElapsed += studioDt;
  const std::uint8_t activeMask = ResolveActiveLayerMask(state, state.selectedEffectId, effect->layerCount);
  for (std::uint32_t l = 0U; l < effect->layerCount; ++l) {
    if ((activeMask & static_cast<std::uint8_t>(1U << l)) != 0U) {
      AdvanceStudioContinuousLayer(world, state, *effect, l, slotIdx, originX, originY, studioDt);
    }
  }
}

[[nodiscard]] bool HasActiveStudioParticles(const octarine::particles::ParticleWorld& world,
                                            const ParticleStudioState& state) noexcept {
  if (state.previewHandle.IsValid() && world.IsAlive(state.previewHandle)) {
    const auto slotIdx = static_cast<std::uint16_t>(state.previewHandle.SlotIndex());
    if (world.Emitters()[slotIdx].activeParticles > 0U) {
      return true;
    }
  }
  return std::ranges::any_of(world.ActiveBlocks(), [&world](const std::uint16_t blockIdx) noexcept {
    return world.Headers()[blockIdx].isStudioPreview && world.Headers()[blockIdx].count > 0U;
  });
}

void SetStudioStatus(ParticleStudioState& state, std::string msg, const bool isError = false) {
  state.statusMessage = std::move(msg);
  state.statusIsError = isError;
}

void CommitEffectEdit(Registry& registry, octarine::particles::ParticleWorld& world,
                      const octarine::particles::EffectId effectId, const octarine::particles::ParticleEffectDef& hot,
                      octarine::particles::EffectAuthoringData cold) {
  const std::string name(world.Effects().EffectName(effectId));
  if (name.empty()) {
    return;
  }
  cold.dirty = true;
  static_cast<void>(world.Effects().UpsertEffect(name, hot, cold));
  world.RefreshTextures(ResolveAssetManager(registry));
  world.RefreshMaterials(ResolveMaterialRegistry(registry));
}

void ShiftLayerMasksOnSwap(LayerPreviewMasks& masks, const std::uint32_t a, const std::uint32_t b) noexcept {
  auto swapBits = [a, b](std::uint8_t& bits) noexcept {
    const bool bitA = (bits & static_cast<std::uint8_t>(1U << a)) != 0U;
    const bool bitB = (bits & static_cast<std::uint8_t>(1U << b)) != 0U;
    if (bitA != bitB) {
      bits ^= static_cast<std::uint8_t>((1U << a) | (1U << b));
    }
  };
  swapBits(masks.soloMask);
  swapBits(masks.muteMask);
}

void ShiftLayerMasksOnRemove(LayerPreviewMasks& masks, const std::uint32_t removedIdx) noexcept {
  auto shiftBits = [removedIdx](std::uint8_t& bits) noexcept {
    const auto lowMask = static_cast<std::uint8_t>((1U << removedIdx) - 1U);
    const auto low = static_cast<std::uint8_t>(bits & lowMask);
    const auto high = static_cast<std::uint8_t>((bits >> 1U) & static_cast<std::uint8_t>(~lowMask));
    bits = static_cast<std::uint8_t>(low | high);
  };
  shiftBits(masks.soloMask);
  shiftBits(masks.muteMask);
}

[[nodiscard]] octarine::particles::ParticleEffectDef MakeStarterEffectHot() noexcept {
  auto hot = octarine::particles::ParticleEffectDef::MakeDefault();
  hot.layerCount = 1U;
  hot.valid = true;
  auto& layer = hot.layers[0];
  layer.burstCount = 24U;
  layer.lifetime = {0.4F, 0.8F};
  layer.speed = {40.0F, 120.0F};
  layer.size = {4.0F, 8.0F};
  layer.blendMode = octarine::BlendMode::Add;
  return hot;
}

[[nodiscard]] octarine::particles::EffectAuthoringData MakeStarterEffectCold(const std::string& name,
                                                                             const std::string& sourcePath) {
  octarine::particles::EffectAuthoringData cold{};
  cold.name = name;
  cold.sourcePath = sourcePath;
  cold.dirty = true;
  octarine::particles::LayerAuthoringData la{};
  la.name = "sparks";
  la.sizeCurve = {{0.0F, 1.0F}, {1.0F, 0.0F}};
  la.colorGradient = {{0.0F, SDL_FColor{1.0F, 0.9F, 0.6F, 1.0F}}, {1.0F, SDL_FColor{1.0F, 0.35F, 0.1F, 0.0F}}};
  cold.layers.push_back(std::move(la));
  return cold;
}

[[nodiscard]] std::string ResolveNewEffectTargetPath(Registry& registry, const std::string& rawPath) {
  if (rawPath.empty()) {
    return {};
  }
  const std::filesystem::path p = octarine::Utf8Path(rawPath);
  const bool hasTraversal = std::ranges::any_of(p, [](const std::filesystem::path& part) { return part == ".."; });
  if (hasTraversal) {
    return {};
  }
  if (const auto* assets = ResolveAssetManager(registry); assets != nullptr && !assets->GetBasePath().empty()) {
    if (p.is_absolute()) {
      const std::filesystem::path baseNorm = octarine::Utf8Path(assets->GetBasePath()).lexically_normal();
      const std::filesystem::path targetNorm = p.lexically_normal();
      const std::filesystem::path rel = targetNorm.lexically_relative(baseNorm);
      if (rel.empty() || std::ranges::any_of(rel, [](const std::filesystem::path& part) { return part == ".."; })) {
        return {};
      }
      return octarine::PathToGenericUtf8(targetNorm);
    }
    return octarine::PathToGenericUtf8((octarine::Utf8Path(assets->GetBasePath()) / p).lexically_normal());
  }
  return octarine::PathToGenericUtf8(p.lexically_normal());
}

void DrawNewEffectPopup(Registry& registry, octarine::particles::ParticleWorld& world, ParticleStudioState& state) {
  if (state.openNewEffectPopup) {
    ImGui::OpenPopup("New Particle Effect");
    state.openNewEffectPopup = false;
  }
  if (!ImGui::BeginPopupModal("New Particle Effect", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    return;
  }
  ImGui::InputText("Effect Name", &state.newEffectName);
  ImGui::InputText("Target File", &state.newEffectPath);

  const bool nameEmpty = state.newEffectName.empty();
  const auto existingId = nameEmpty ? octarine::particles::EffectId{} : world.Effects().FindEffect(state.newEffectName);
  const bool nameExists = existingId.IsValid() && world.Effects().GetEffect(existingId) != nullptr;
  if (nameExists) {
    ImGui::TextColored(ImVec4(1.0F, 0.55F, 0.35F, 1.0F), "An effect named '%s' already exists.",
                       state.newEffectName.c_str());
  }
  ImGui::BeginDisabled(nameEmpty || nameExists);
  if (ImGui::Button("Create") && !nameEmpty && !nameExists) {
    const std::string resolvedPath = ResolveNewEffectTargetPath(registry, state.newEffectPath);
    const auto hot = MakeStarterEffectHot();
    const auto cold = MakeStarterEffectCold(state.newEffectName, resolvedPath);
    const auto newId = world.Effects().UpsertEffect(state.newEffectName, hot, cold);
    if (newId.IsValid()) {
      state.selectedEffectId = newId;
      state.selectedLayerIdx = 0U;
      state.pendingBurst = true;
      SetStudioStatus(state, "Created effect '" + state.newEffectName + "'");
    }
    ImGui::CloseCurrentPopup();
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  if (ImGui::Button("Cancel")) {
    ImGui::CloseCurrentPopup();
  }
  ImGui::EndPopup();
}

void DrawEffectBrowserToolbar(Registry& registry, octarine::particles::ParticleWorld& world,
                              ParticleStudioState& state) {
  if (ImGui::Button("+ New")) {
    state.openNewEffectPopup = true;
  }
  ImGui::SameLine();
  const auto* auth = world.Effects().GetAuthoring(state.selectedEffectId);
  const auto* eff = world.Effects().GetEffect(state.selectedEffectId);
  const bool canReload = (auth != nullptr && eff != nullptr && !auth->sourcePath.empty());
  ImGui::BeginDisabled(!canReload);
  if (ImGui::Button("Reload")) {
    const auto res = octarine::particles::LoadPresetsFromFile(world, ResolveAssetManager(registry), auth->sourcePath,
                                                              eff->sceneScoped);
    if (res.ok) {
      SetStudioStatus(state, "Reloaded " + std::to_string(res.loadedCount) + " effect(s)");
    } else {
      SetStudioStatus(state, "Reload failed: " + res.error, true);
    }
  }
  ImGui::EndDisabled();

  if (auto* cfg = registry.TryGet<GameConfig>()) {
    ImGui::Checkbox("Auto Hot-Reload", &cfg->GetEngineOptions().hotReloadEnabled);
  }
  ImGui::SetNextItemWidth(-1.0F);
  ImGui::InputTextWithHint("##fx_search", "Filter effects...", &state.searchFilter);
}

void DrawEffectBrowserPane(Registry& registry, octarine::particles::ParticleWorld& world, ParticleStudioState& state) {
  DrawEffectBrowserToolbar(registry, world, state);
  ImGui::Separator();

  if (!ImGui::BeginChild("##fx_list", ImVec2(0.0F, 0.0F), true)) {
    ImGui::EndChild();
    return;
  }

  std::vector<std::pair<std::string, octarine::particles::EffectId>> entries;
  const std::uint32_t count = world.Effects().EffectCount();
  entries.reserve(count);
  for (std::uint32_t idx = 1U; idx <= count; ++idx) {
    const octarine::particles::EffectId id{idx};
    if (world.Effects().GetEffect(id) == nullptr) {
      continue;
    }
    const std::string_view name = world.Effects().EffectName(id);
    if (ContainsCaseInsensitive(name, state.searchFilter)) {
      entries.emplace_back(std::string(name), id);
    }
  }
  std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

  for (const auto& [name, id] : entries) {
    const auto* auth = world.Effects().GetAuthoring(id);
    const std::string label = (auth != nullptr && auth->dirty) ? (name + " *") : name;
    const bool isSel = (id == state.selectedEffectId);
    ImGui::PushID(static_cast<int>(id.value));
    if (ImGui::Selectable(label.c_str(), isSel)) {
      state.selectedEffectId = id;
      state.selectedLayerIdx = 0U;
      state.loopTimer = 0.0F;
    }
    ImGui::PopID();
  }
  ImGui::EndChild();
}

void DrawTransportBar(Registry& registry, octarine::particles::ParticleWorld& world, ParticleStudioState& state) {
  if (ImGui::Button("Burst / Play")) {
    state.previewPaused = false;
    state.pendingBurst = true;
    state.loopTimer = 0.0F;
  }
  ImGui::SameLine();
  ImGui::Checkbox("Loop", &state.loopEnabled);
  if (state.loopEnabled) {
    ImGui::SameLine();
    ImGui::SetNextItemWidth(62.0F);
    ImGui::DragFloat("##loop_int", &state.loopInterval, 0.05F, 0.05F, 10.0F, "%.2fs");
  }
  ImGui::SameLine();
  if (ImGui::Button(state.previewPaused ? "Resume" : "Pause")) {
    state.previewPaused = !state.previewPaused;
  }
  ImGui::SameLine();
  if (ImGui::Button("Step (1/60s)")) {
    state.previewPaused = true;
    state.pendingStep = true;
  }
  ImGui::SameLine();
  if (ImGui::Button("Clear")) {
    ClearStudioPreview(world, state);
  }

  ImGui::SameLine();
  ImGui::SetNextItemWidth(105.0F);
  ImGui::SliderFloat("Scale", &state.timeScale, 0.05F, 2.0F, "%.2fx");
  if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
    state.timeScale = 1.0F;
  }

  ImGui::SameLine();
  static constexpr const char* kOrigins[] = {"Viewport Center", "Alt+Click World", "Selected Entity"};
  int originIdx = static_cast<int>(state.originMode);
  ImGui::SetNextItemWidth(135.0F);
  if (ImGui::Combo("Origin", &originIdx, kOrigins, 3)) {
    state.originMode = static_cast<PreviewOriginMode>(originIdx);
  }
  float ox = 0.0F;
  float oy = 0.0F;
  ResolvePreviewOrigin(registry, state, ox, oy);
  ImGui::SameLine();
  ImGui::TextDisabled("(%.0f, %.0f)", static_cast<double>(ox), static_cast<double>(oy));
}

void DrawPolicyAndTelemetryStrip(octarine::particles::ParticleWorld& world, ParticleStudioState& state) {
  bool reducedFlash = world.ReducedFlash();
  if (ImGui::Checkbox("Reduced Flash", &reducedFlash)) {
    world.SetReducedFlash(reducedFlash);
  }
  ImGui::SameLine();
  static constexpr const char* kTiers[] = {"Tier 0 (Low)", "Tier 1 (Med)", "Tier 2 (High)", "Tier 3 (Ultra)"};
  int tier = static_cast<int>(world.QualityTier());
  ImGui::SetNextItemWidth(118.0F);
  if (ImGui::Combo("Quality", &tier, kTiers, 4)) {
    world.SetQualityTier(static_cast<std::uint8_t>(std::clamp(tier, 0, 3)));
  }

  ImGui::SameLine();
  static constexpr std::array<float, 4> kBudgets{0.35F, 0.60F, 1.0F, 1.25F};
  static constexpr std::array<const char*, 4> kBudgetLabels{"0.35x", "0.60x", "1.0x", "1.25x"};
  const float curBudget = world.BudgetScale();
  int budgetIdx = 2;
  for (std::size_t i = 0U; i < kBudgets.size(); ++i) {
    if (std::abs(curBudget - kBudgets[i]) < 0.02F) {
      budgetIdx = static_cast<int>(i);
    }
  }
  ImGui::SetNextItemWidth(76.0F);
  if (ImGui::Combo("Budget", &budgetIdx, kBudgetLabels.data(), static_cast<int>(kBudgetLabels.size()))) {
    world.SetBudgetScale(kBudgets[static_cast<std::size_t>(budgetIdx)]);
  }
  ImGui::SameLine();
  ImGui::Checkbox("Draw Gizmos", &state.drawGizmos);

  ImGui::TextDisabled(
      "Active: %u/%u | Blocks: %u (2.5D: %u) | Batches: %u | Dropped B/Q: %u/%u | Sim: %.3fms | Render: %.3fms",
      world.ActiveParticleCount(), world.MaxActive(), world.ActiveBlockCount(), world.ActiveHeightBlockCount(),
      world.LastBatchCount(), world.DroppedBursts(), world.DroppedQuads(), world.LastSimUs() * 0.001,
      world.LastRenderUs() * 0.001);
}

[[nodiscard]] std::vector<octarine::particles::EffectId> CollectEffectsForSourceFile(
    const octarine::particles::ParticleEffectRegistry& effects, const std::string_view sourcePath) {
  const std::string targetNorm = NormalizePathKey(sourcePath);
  std::vector<octarine::particles::EffectId> ids;
  for (std::uint32_t idx = 1U; idx <= effects.EffectCount(); ++idx) {
    const octarine::particles::EffectId id{idx};
    if (const auto* a = effects.GetAuthoring(id);
        a != nullptr && !a->sourcePath.empty() && NormalizePathKey(a->sourcePath) == targetNorm) {
      ids.push_back(id);
    }
  }
  return ids;
}

void DrawExportToolbar(Registry& registry, octarine::particles::ParticleWorld& world, ParticleStudioState& state,
                       const octarine::particles::EffectAuthoringData& auth) {
  if (ImGui::Button("Copy as Lua")) {
    const std::string lua = octarine::particles::SerializeEffectToLua(world.Effects(), state.selectedEffectId);
    ImGui::SetClipboardText(lua.c_str());
    SetStudioStatus(state, "Copied effect Lua to clipboard");
  }
  ImGui::SameLine();
  const bool hasPath = !auth.sourcePath.empty();
  ImGui::BeginDisabled(!hasPath);
  if (ImGui::Button("Copy File Lua")) {
    const auto ids = CollectEffectsForSourceFile(world.Effects(), auth.sourcePath);
    const std::string lua = octarine::particles::SerializeEffectsToLua(world.Effects(), ids);
    ImGui::SetClipboardText(lua.c_str());
    SetStudioStatus(state, "Copied " + std::to_string(ids.size()) + " effect(s) to clipboard");
  }
  ImGui::SameLine();
  if (ImGui::Button("Save to File")) {
    auto* hotReload = registry.TryGet<octarine::particles::ParticleEffectHotReload>();
    const auto* assets = ResolveAssetManager(registry);
    const std::string sandboxRoot = (assets != nullptr) ? assets->GetBasePath() : std::string{};
    const SaveParticleFileResult res = SaveParticleEffectsToFile(world, auth.sourcePath, hotReload, sandboxRoot);
    if (res.ok) {
      SetStudioStatus(state, "Saved " + std::to_string(res.savedCount) + " effect(s) to " + auth.sourcePath);
    } else {
      SetStudioStatus(state, "Save failed: " + res.error, true);
    }
  }
  ImGui::EndDisabled();

  if (!state.statusMessage.empty()) {
    ImGui::SameLine();
    const ImVec4 col = state.statusIsError ? ImVec4(1.0F, 0.42F, 0.42F, 1.0F) : ImVec4(0.45F, 0.92F, 0.58F, 1.0F);
    ImGui::TextColored(col, "%s", state.statusMessage.c_str());
  }
}

[[nodiscard]] bool DrawLayerReorderAndAddButtons(octarine::particles::ParticleEffectDef& hot,
                                                 octarine::particles::EffectAuthoringData& cold,
                                                 ParticleStudioState& state, LayerPreviewMasks& masks) {
  bool edited = false;
  const bool atMaxLayers = hot.layerCount >= octarine::particles::kMaxLayersPerEffect;
  ImGui::BeginDisabled(atMaxLayers);
  if (ImGui::SmallButton("+ Layer") && !atMaxLayers) {
    const std::uint32_t nextIdx = hot.layerCount++;
    hot.layers[nextIdx] = octarine::particles::EmitterLayerDef::MakeDefault();
    hot.layers[nextIdx].burstCount = 16U;
    octarine::particles::LayerAuthoringData la{};
    la.name = "layer_" + std::to_string(nextIdx + 1U);
    cold.layers.resize(hot.layerCount);
    cold.layers[nextIdx] = std::move(la);
    state.selectedLayerIdx = nextIdx;
    edited = true;
  }
  ImGui::SameLine();
  if (ImGui::SmallButton("Dup") && !atMaxLayers && state.selectedLayerIdx < hot.layerCount) {
    const std::uint32_t nextIdx = hot.layerCount++;
    hot.layers[nextIdx] = hot.layers[state.selectedLayerIdx];
    cold.layers.resize(hot.layerCount);
    cold.layers[nextIdx] = cold.layers[state.selectedLayerIdx];
    cold.layers[nextIdx].name += "_copy";
    state.selectedLayerIdx = nextIdx;
    edited = true;
  }
  ImGui::EndDisabled();

  ImGui::SameLine();
  ImGui::BeginDisabled(hot.layerCount <= 1U);
  if (ImGui::SmallButton("Del") && state.selectedLayerIdx < hot.layerCount) {
    const std::uint32_t rm = state.selectedLayerIdx;
    for (std::uint32_t i = rm; i + 1U < hot.layerCount; ++i) {
      hot.layers[i] = hot.layers[i + 1U];
    }
    --hot.layerCount;
    if (rm < cold.layers.size()) {
      cold.layers.erase(cold.layers.begin() + static_cast<std::ptrdiff_t>(rm));
    }
    ShiftLayerMasksOnRemove(masks, rm);
    state.selectedLayerIdx = std::min(state.selectedLayerIdx, hot.layerCount - 1U);
    edited = true;
  }
  ImGui::EndDisabled();

  ImGui::SameLine();
  ImGui::BeginDisabled(state.selectedLayerIdx == 0U);
  if (ImGui::SmallButton("Up")) {
    const std::uint32_t a = state.selectedLayerIdx;
    const std::uint32_t b = a - 1U;
    std::swap(hot.layers[a], hot.layers[b]);
    std::swap(cold.layers[a], cold.layers[b]);
    ShiftLayerMasksOnSwap(masks, a, b);
    state.selectedLayerIdx = b;
    edited = true;
  }
  ImGui::EndDisabled();

  ImGui::SameLine();
  ImGui::BeginDisabled(state.selectedLayerIdx + 1U >= hot.layerCount);
  if (ImGui::SmallButton("Down")) {
    const std::uint32_t a = state.selectedLayerIdx;
    const std::uint32_t b = a + 1U;
    std::swap(hot.layers[a], hot.layers[b]);
    std::swap(cold.layers[a], cold.layers[b]);
    ShiftLayerMasksOnSwap(masks, a, b);
    state.selectedLayerIdx = b;
    edited = true;
  }
  ImGui::EndDisabled();
  return edited;
}

void DrawLayerToggleBit(const char* label, const bool active, const ImVec4 activeCol, std::uint8_t& mask,
                        const std::uint8_t bit) {
  if (active) {
    ImGui::PushStyleColor(ImGuiCol_Button, activeCol);
  }
  if (ImGui::SmallButton(label)) {
    mask ^= bit;
  }
  if (active) {
    ImGui::PopStyleColor();
  }
}

void DrawLayerStackRow(const octarine::particles::ParticleEffectDef& hot,
                       const octarine::particles::EffectAuthoringData& cold, const std::uint32_t idx,
                       LayerPreviewMasks& masks, ParticleStudioState& state) {
  ImGui::PushID(static_cast<int>(idx));
  const auto bit = static_cast<std::uint8_t>(1U << idx);
  DrawLayerToggleBit("S", (masks.soloMask & bit) != 0U, ImVec4(0.75F, 0.58F, 0.12F, 1.0F), masks.soloMask, bit);
  ImGui::SameLine();
  DrawLayerToggleBit("M", (masks.muteMask & bit) != 0U, ImVec4(0.72F, 0.22F, 0.22F, 1.0F), masks.muteMask, bit);
  ImGui::SameLine();

  const std::string& lname = (idx < cold.layers.size() && !cold.layers[idx].name.empty())
                                 ? cold.layers[idx].name
                                 : ("Layer " + std::to_string(idx + 1U));
  const std::string rowLabel = std::to_string(idx) + ": " + lname + (hot.layers[idx].enabled ? "" : " [off]");
  if (ImGui::Selectable(rowLabel.c_str(), state.selectedLayerIdx == idx)) {
    state.selectedLayerIdx = idx;
  }
  ImGui::PopID();
}

[[nodiscard]] bool DrawLayerStackSection(octarine::particles::ParticleEffectDef& hot,
                                         octarine::particles::EffectAuthoringData& cold, ParticleStudioState& state) {
  bool edited = false;
  static constexpr const char* kClocks[] = {"Sim", "Unscaled"};
  int clockIdx = (hot.clock == octarine::particles::EmitterClock::Unscaled) ? 1 : 0;
  ImGui::SetNextItemWidth(100.0F);
  if (ImGui::Combo("Clock", &clockIdx, kClocks, 2)) {
    hot.clock = (clockIdx == 1) ? octarine::particles::EmitterClock::Unscaled : octarine::particles::EmitterClock::Sim;
    edited = true;
  }
  ImGui::SameLine();
  ImGui::SetNextItemWidth(-1.0F);
  if (ImGui::InputText("Source Path", &cold.sourcePath)) {
    edited = true;
  }

  auto& masks = GetLayerMasks(state, state.selectedEffectId);
  edited = DrawLayerReorderAndAddButtons(hot, cold, state, masks) || edited;

  for (std::uint32_t i = 0U; i < hot.layerCount; ++i) {
    DrawLayerStackRow(hot, cold, i, masks, state);
  }
  return edited;
}

[[nodiscard]] bool EditFloatRange(const char* label, octarine::particles::FloatRange& range, const float speed,
                                  const float minLimit, const float maxLimit) {
  std::array<float, 2> vals{range.min, range.max};
  if (!ImGui::DragFloat2(label, vals.data(), speed, minLimit, maxLimit, "%.2f")) {
    return false;
  }
  range.min = std::min(vals[0], vals[1]);
  range.max = std::max(vals[0], vals[1]);
  return true;
}

[[nodiscard]] bool EditAngleRangeDeg(const char* label, octarine::particles::FloatRange& radRange) {
  std::array<float, 2> deg{radRange.min * kRadToDeg, radRange.max * kRadToDeg};
  if (!ImGui::DragFloat2(label, deg.data(), 1.0F, -720.0F, 720.0F, "%.1f deg")) {
    return false;
  }
  radRange.min = std::min(deg[0], deg[1]) * kDegToRad;
  radRange.max = std::max(deg[0], deg[1]) * kDegToRad;
  return true;
}

[[nodiscard]] bool DrawShapeParameters(octarine::particles::EmitterLayerDef& layer) {
  bool edited = false;
  static constexpr const char* kShapes[] = {"Point", "Circle", "Ring", "Box", "Line", "Cone"};
  int shapeIdx = static_cast<int>(layer.shapeType);
  if (ImGui::Combo("Shape Type", &shapeIdx, kShapes, 6)) {
    layer.shapeType = static_cast<octarine::particles::EmitShapeType>(shapeIdx);
    edited = true;
  }
  switch (layer.shapeType) {
    case octarine::particles::EmitShapeType::Circle:
      edited = ImGui::DragFloat("Shape Radius", &layer.shapeRadius, 1.0F, 0.0F, 2000.0F) || edited;
      break;
    case octarine::particles::EmitShapeType::Ring:
      edited = ImGui::DragFloat("Shape Radius", &layer.shapeRadius, 1.0F, 0.0F, 2000.0F) || edited;
      edited = ImGui::DragFloat("Inner Radius", &layer.shapeInnerRadius, 1.0F, 0.0F, layer.shapeRadius) || edited;
      break;
    case octarine::particles::EmitShapeType::Box:
      edited = ImGui::DragFloat("Shape Width", &layer.shapeWidth, 1.0F, 0.0F, 2000.0F) || edited;
      edited = ImGui::DragFloat("Shape Height", &layer.shapeHeight, 1.0F, 0.0F, 2000.0F) || edited;
      break;
    case octarine::particles::EmitShapeType::Line:
      edited = ImGui::DragFloat("Shape Width", &layer.shapeWidth, 1.0F, 0.0F, 2000.0F) || edited;
      break;
    case octarine::particles::EmitShapeType::Cone: {
      edited = ImGui::DragFloat("Shape Radius", &layer.shapeRadius, 1.0F, 0.0F, 2000.0F) || edited;
      float spreadDeg = layer.shapeAngleSpread * kRadToDeg;
      if (ImGui::DragFloat("Cone Half-Angle", &spreadDeg, 1.0F, 0.0F, 180.0F, "%.1f deg")) {
        layer.shapeAngleSpread = spreadDeg * kDegToRad;
        edited = true;
      }
      break;
    }
    case octarine::particles::EmitShapeType::Point:
    default:
      break;
  }
  edited = ImGui::Checkbox("Emit Outward", &layer.emitOutward) || edited;
  return edited;
}

[[nodiscard]] bool DrawEmissionAndShapeSection(octarine::particles::EmitterLayerDef& layer,
                                               octarine::particles::LayerAuthoringData& la) {
  if (!ImGui::CollapsingHeader("Emission & Shape", ImGuiTreeNodeFlags_DefaultOpen)) {
    return false;
  }
  bool edited = false;
  edited = ImGui::InputText("Layer Name", &la.name) || edited;
  edited = ImGui::Checkbox("Enabled", &layer.enabled) || edited;
  ImGui::SameLine();
  edited = ImGui::Checkbox("Looping", &layer.looping) || edited;

  int minTier = static_cast<int>(layer.qualityMinTier);
  if (ImGui::SliderInt("Min Quality Tier", &minTier, 0, 3)) {
    layer.qualityMinTier = static_cast<std::uint8_t>(std::clamp(minTier, 0, 3));
    edited = true;
  }
  int burst = static_cast<int>(layer.burstCount);
  if (ImGui::DragInt("Burst Count", &burst, 1.0F, 0, 10000)) {
    layer.burstCount = static_cast<std::uint32_t>(std::max(0, burst));
    edited = true;
  }
  edited = ImGui::DragFloat("Emission Rate (/s)", &layer.emissionRate, 1.0F, 0.0F, 10000.0F) || edited;
  edited = ImGui::DragFloat("Start Delay (s)", &layer.startDelay, 0.05F, 0.0F, 60.0F) || edited;
  edited = ImGui::DragFloat("Duration (s)", &layer.duration, 0.05F, 0.0F, 60.0F) || edited;
  int maxP = static_cast<int>(layer.maxParticles);
  if (ImGui::DragInt("Max Particles (0=unlim)", &maxP, 4.0F, 0, 65536)) {
    layer.maxParticles = static_cast<std::uint32_t>(std::max(0, maxP));
    edited = true;
  }
  edited = EditFloatRange("Lifetime (s)", layer.lifetime, 0.02F, 0.01F, 60.0F) || edited;
  edited = EditFloatRange("Size (px)", layer.size, 0.2F, 0.5F, 512.0F) || edited;
  edited = ImGui::DragFloat("Aspect Ratio", &layer.aspectRatio, 0.02F, 0.1F, 10.0F) || edited;
  edited = DrawShapeParameters(layer) || edited;
  return edited;
}

[[nodiscard]] bool DrawHeight25DSubSection(octarine::particles::EmitterLayerDef& layer) {
  bool edited = ImGui::Checkbox("Enable 2.5D Height / Bounce", &layer.hasHeight);
  if (!layer.hasHeight) {
    return edited;
  }
  edited = EditFloatRange("Initial Z", layer.initialZ, 0.5F, 0.0F, 1000.0F) || edited;
  edited = EditFloatRange("Initial Vz", layer.initialVz, 2.0F, -2000.0F, 2000.0F) || edited;
  edited = ImGui::DragFloat("Gravity Z", &layer.gravityZ, 5.0F, -5000.0F, 5000.0F) || edited;
  edited = ImGui::SliderFloat("Restitution", &layer.restitution, 0.0F, 1.0F) || edited;
  edited = ImGui::SliderFloat("Ground Friction", &layer.groundFriction, 0.0F, 1.0F) || edited;
  edited = ImGui::DragFloat("Z Scale", &layer.zScale, 0.05F, 0.0F, 4.0F) || edited;
  edited = ImGui::Checkbox("Draw Shadow", &layer.drawShadow) || edited;
  if (layer.drawShadow) {
    edited = ImGui::SliderFloat("Shadow Alpha", &layer.shadowAlpha, 0.0F, 1.0F) || edited;
    edited = ImGui::DragFloat("Shadow Scale", &layer.shadowScale, 0.05F, 0.1F, 4.0F) || edited;
  }
  return edited;
}

[[nodiscard]] bool DrawMotionAndHeightSection(octarine::particles::EmitterLayerDef& layer) {
  if (!ImGui::CollapsingHeader("Motion & 2.5D Z/Bounce")) {
    return false;
  }
  bool edited = false;
  edited = EditFloatRange("Speed (px/s)", layer.speed, 2.0F, 0.0F, 5000.0F) || edited;
  edited = EditAngleRangeDeg("Angle", layer.angleRad) || edited;
  edited = EditAngleRangeDeg("Initial Rot", layer.initialRot) || edited;
  edited = EditAngleRangeDeg("Angular Vel", layer.angVel) || edited;
  edited = ImGui::Checkbox("Align to Velocity", &layer.alignToVelocity) || edited;

  std::array<float, 2> grav{layer.gravityX, layer.gravityY};
  if (ImGui::DragFloat2("Gravity (X, Y)", grav.data(), 2.0F, -5000.0F, 5000.0F)) {
    layer.gravityX = grav[0];
    layer.gravityY = grav[1];
    edited = true;
  }
  edited = ImGui::DragFloat("Drag", &layer.drag, 0.05F, 0.0F, 30.0F) || edited;
  ImGui::Separator();
  edited = DrawHeight25DSubSection(layer) || edited;
  return edited;
}

[[nodiscard]] bool DrawAttractorsSection(const octarine::particles::ParticleWorld& world,
                                         octarine::particles::EmitterLayerDef& layer) {
  if (!ImGui::CollapsingHeader("Attractors")) {
    return false;
  }
  bool edited = false;
  ImGui::TextUnformatted("Channel Mask Bits (0..7):");
  for (std::uint32_t bit = 0U; bit < 8U; ++bit) {
    if (bit > 0U) ImGui::SameLine();
    bool on = (layer.attractorMask & (1U << bit)) != 0U;
    char lbl[16]{};
    std::snprintf(lbl, sizeof(lbl), "%u##amask_%u", bit, bit);
    if (ImGui::Checkbox(lbl, &on)) {
      layer.attractorMask = on ? (layer.attractorMask | (1U << bit)) : (layer.attractorMask & ~(1U << bit));
      edited = true;
    }
  }
  std::uint32_t maskVal = layer.attractorMask;
  if (ImGui::InputScalar("Raw Mask (hex)", ImGuiDataType_U32, &maskVal, nullptr, nullptr, "%08X",
                         ImGuiInputTextFlags_CharsHexadecimal)) {
    layer.attractorMask = maskVal;
    edited = true;
  }

  std::uint32_t activeAttractors = 0U;
  for (const auto& slot : world.Attractors()) {
    if (slot.inUse && slot.enabled) {
      ++activeAttractors;
    }
  }
  ImGui::TextDisabled("Active World Attractors: %u / %u", activeAttractors,
                      octarine::particles::ParticleWorld::kMaxAttractors);
  return edited;
}

[[nodiscard]] bool DrawTexturePicker(AssetManager* assets, octarine::particles::LayerAuthoringData& la) {
  bool edited = ImGui::InputText("Texture Asset ID", &la.textureAssetId);
  if (assets == nullptr) {
    return edited;
  }
  const char* preview = la.textureAssetId.empty() ? "<white quad>" : la.textureAssetId.c_str();
  if (!ImGui::BeginCombo("Pick Texture", preview)) {
    return edited;
  }
  if (ImGui::Selectable("<white quad>", la.textureAssetId.empty())) {
    la.textureAssetId.clear();
    edited = true;
  }
  std::set<std::string> ids;
  for (const auto& [id, tex] : assets->GetTextures()) {
    static_cast<void>(tex);
    ids.insert(id);
  }
  for (const auto& [id, entry] : assets->GetCatalog().Entries()) {
    if (entry.type == AssetType::Texture) {
      ids.insert(id);
    }
  }
  for (const std::string& id : ids) {
    if (ImGui::Selectable(id.c_str(), id == la.textureAssetId)) {
      la.textureAssetId = id;
      edited = true;
    }
  }
  ImGui::EndCombo();
  return edited;
}

[[nodiscard]] bool DrawMaterialPicker(const MaterialRegistry* materials, octarine::particles::EmitterLayerDef& layer,
                                      octarine::particles::LayerAuthoringData& la) {
  bool edited = ImGui::InputText("Material / Shader", &la.materialName);
  if (edited && la.materialName.empty()) {
    layer.materialId = 0U;
  }
  if (materials == nullptr) {
    return edited;
  }
  const char* preview = la.materialName.empty() ? "<default>" : la.materialName.c_str();
  if (!ImGui::BeginCombo("Pick Material", preview)) {
    return edited;
  }
  if (ImGui::Selectable("<default>", la.materialName.empty() && layer.materialId == 0U)) {
    la.materialName.clear();
    layer.materialId = 0U;
    edited = true;
  }
  const std::size_t shaderCount = materials->GetShaderCount();
  for (std::size_t i = 1U; i <= shaderCount; ++i) {
    const auto info = materials->GetShaderWatchInfo(static_cast<MaterialRegistry::ShaderHandle>(i));
    if (!info.has_value() || info->id.empty()) {
      continue;
    }
    if (ImGui::Selectable(info->id.c_str(), la.materialName == info->id)) {
      la.materialName = info->id;
      edited = true;
    }
  }
  ImGui::EndCombo();
  return edited;
}

[[nodiscard]] bool DrawFlipbookControls(octarine::particles::EmitterLayerDef& layer) {
  bool edited = false;
  int cols = static_cast<int>(layer.flipbookCols);
  int rows = static_cast<int>(layer.flipbookRows);
  if (ImGui::DragInt("Flipbook Cols", &cols, 1.0F, 1, 16)) {
    layer.flipbookCols = static_cast<std::uint8_t>(std::clamp(cols, 1, 16));
    layer.uvFrameCount = 0U;
    edited = true;
  }
  if (ImGui::DragInt("Flipbook Rows", &rows, 1.0F, 1, 16)) {
    layer.flipbookRows = static_cast<std::uint8_t>(std::clamp(rows, 1, 16));
    layer.uvFrameCount = 0U;
    edited = true;
  }
  edited = ImGui::DragFloat("Flipbook FPS", &layer.flipbookFps, 0.5F, 0.0F, 120.0F) || edited;
  edited = ImGui::Checkbox("Flipbook Loop", &layer.flipbookLoop) || edited;
  ImGui::SameLine();
  edited = ImGui::Checkbox("Random Start Frame", &layer.flipbookRandomStart) || edited;
  return edited;
}

[[nodiscard]] bool DrawRenderModeAndBlendControls(octarine::particles::EmitterLayerDef& layer) {
  bool edited = false;
  static constexpr const char* kRenderModes[] = {"Quad", "Sprite", "Stretched", "Ring"};
  int rmIdx = static_cast<int>(layer.renderMode);
  if (ImGui::Combo("Render Mode", &rmIdx, kRenderModes, 4)) {
    layer.renderMode = static_cast<octarine::particles::ParticleRenderMode>(rmIdx);
    edited = true;
  }
  if (layer.renderMode == octarine::particles::ParticleRenderMode::Stretched) {
    edited = ImGui::DragFloat("Stretch Scale", &layer.stretchScale, 0.005F, 0.0F, 2.0F) || edited;
    edited = ImGui::DragFloat("Min Stretch", &layer.minStretch, 0.1F, 0.5F, 32.0F) || edited;
    edited = ImGui::DragFloat("Max Stretch", &layer.maxStretch, 0.2F, 1.0F, 64.0F) || edited;
  }

  static constexpr const char* kBlendModes[] = {"None", "Blend", "Add", "Mod", "Mul", "BlendPremultiplied"};
  int bmIdx = static_cast<int>(layer.blendMode);
  if (ImGui::Combo("Blend Mode", &bmIdx, kBlendModes, 6)) {
    layer.blendMode = static_cast<octarine::BlendMode>(bmIdx);
    edited = true;
  }
  edited = ImGui::DragInt("Render Layer", &layer.layer, 1.0F, -100, 1000) || edited;
  edited = ImGui::Checkbox("Screen-Fixed", &layer.isFixed) || edited;
  ImGui::SameLine();
  edited = ImGui::Checkbox("Snap to Pixel", &layer.snapToPixel) || edited;
  return edited;
}

[[nodiscard]] bool DrawRenderingSection(Registry& registry, octarine::particles::EmitterLayerDef& layer,
                                        octarine::particles::LayerAuthoringData& la) {
  if (!ImGui::CollapsingHeader("Rendering")) {
    return false;
  }
  bool edited = DrawRenderModeAndBlendControls(layer);
  edited = DrawTexturePicker(ResolveAssetManager(registry), la) || edited;
  edited = DrawFlipbookControls(layer) || edited;
  edited = DrawMaterialPicker(ResolveMaterialRegistry(registry), layer, la) || edited;

  static constexpr const char* kVColorModes[] = {"RGBA", "ShaderData"};
  int vcIdx = static_cast<int>(layer.vertexColorMode);
  if (ImGui::Combo("Vertex Color Mode", &vcIdx, kVColorModes, 2)) {
    layer.vertexColorMode = static_cast<octarine::particles::VertexColorMode>(vcIdx);
    edited = true;
  }
  if (layer.vertexColorMode == octarine::particles::VertexColorMode::ShaderData) {
    edited = ImGui::DragFloat("Shader Speed Ref", &layer.shaderSpeedRef, 5.0F, 1.0F, 5000.0F) || edited;
  }
  return edited;
}

[[nodiscard]] bool DrawReducedFlashSection(octarine::particles::EmitterLayerDef& layer) {
  if (!ImGui::CollapsingHeader("Reduced Flash Override")) {
    return false;
  }
  auto& rf = layer.reducedFlash;
  bool edited = false;
  edited = ImGui::Checkbox("Disable Layer under Reduced Flash", &rf.disableLayer) || edited;
  edited = ImGui::SliderFloat("RF Count Scale", &rf.countScale, 0.0F, 1.0F) || edited;
  edited = ImGui::SliderFloat("RF Alpha Scale", &rf.alphaScale, 0.0F, 1.0F) || edited;
  edited = ImGui::SliderFloat("RF Size Scale", &rf.sizeScale, 0.1F, 1.5F) || edited;
  edited = ImGui::Checkbox("Override Blend Mode", &rf.hasBlendOverride) || edited;
  if (rf.hasBlendOverride) {
    static constexpr const char* kBlendModes[] = {"None", "Blend", "Add", "Mod", "Mul", "BlendPremultiplied"};
    int ovIdx = static_cast<int>(rf.blendOverride);
    if (ImGui::Combo("RF Blend Mode", &ovIdx, kBlendModes, 6)) {
      rf.blendOverride = static_cast<octarine::BlendMode>(ovIdx);
      edited = true;
    }
  }
  return edited;
}

[[nodiscard]] bool DrawCurvesSection(octarine::particles::LayerAuthoringData& la) {
  if (!ImGui::CollapsingHeader("Curves & Color Gradient", ImGuiTreeNodeFlags_DefaultOpen)) {
    return false;
  }
  bool edited = false;
  edited = DrawColorGradientEditor("Color Gradient", la.colorGradient, la.colorInterp) || edited;
  ImGui::Separator();
  edited = DrawFloatCurveEditor("Size Curve", la.sizeCurve, la.sizeInterp, 0.0F, 3.0F) || edited;
  ImGui::Separator();
  edited = DrawFloatCurveEditor("Speed Curve", la.speedCurve, la.speedInterp, 0.0F, 3.0F) || edited;
  ImGui::Separator();
  edited = DrawFloatCurveEditor("Rotation Curve", la.rotCurve, la.rotInterp, -3.0F, 3.0F) || edited;
  return edited;
}

void DrawInspectorPane(Registry& registry, octarine::particles::ParticleWorld& world, ParticleStudioState& state) {
  const auto* effPtr = world.Effects().GetEffect(state.selectedEffectId);
  const auto* authPtr = world.Effects().GetAuthoring(state.selectedEffectId);
  if (effPtr == nullptr || authPtr == nullptr || effPtr->layerCount == 0U) {
    ImGui::TextDisabled("Select an effect from the browser or click + New.");
    return;
  }

  octarine::particles::ParticleEffectDef hot = *effPtr;
  octarine::particles::EffectAuthoringData cold = *authPtr;
  if (cold.layers.size() < hot.layerCount) {
    cold.layers.resize(hot.layerCount);
  }
  state.selectedLayerIdx = std::min(state.selectedLayerIdx, hot.layerCount - 1U);

  DrawExportToolbar(registry, world, state, cold);
  ImGui::Separator();

  bool edited = DrawLayerStackSection(hot, cold, state);
  ImGui::Separator();

  if (ImGui::BeginChild("##layer_props", ImVec2(0.0F, 0.0F), false)) {
    auto& layer = hot.layers[state.selectedLayerIdx];
    auto& la = cold.layers[state.selectedLayerIdx];
    edited = DrawEmissionAndShapeSection(layer, la) || edited;
    edited = DrawMotionAndHeightSection(layer) || edited;
    edited = DrawAttractorsSection(world, layer) || edited;
    edited = DrawRenderingSection(registry, layer, la) || edited;
    edited = DrawReducedFlashSection(layer) || edited;
    ImGui::PushID(static_cast<int>((state.selectedEffectId.value << 4U) | (state.selectedLayerIdx & 0x0FU)));
    edited = DrawCurvesSection(la) || edited;
    ImGui::PopID();
  }
  ImGui::EndChild();

  if (edited) {
    CommitEffectEdit(registry, world, state.selectedEffectId, hot, std::move(cold));
  }
}

void DriveLiveUnpausedPreview(Registry& registry, octarine::particles::ParticleWorld& world,
                              ParticleStudioState& state) {
  const auto* cfg = registry.TryGet<GameConfig>();
  const bool gameplayPaused =
      (cfg != nullptr && cfg->GetEngineOptions().isPaused && !cfg->GetEngineOptions().stepFrame);
  if (gameplayPaused) {
    return;
  }

  float ox = 0.0F;
  float oy = 0.0F;
  ResolvePreviewOrigin(registry, state, ox, oy);

  if (state.pendingBurst) {
    state.pendingBurst = false;
    EmitStudioBurst(world, state, ox, oy);
  }
  if (state.pendingStep) {
    state.pendingStep = false;
    AdvanceStudioEmission(world, state, ox, oy, kStepDt);
    world.SetStudioPreviewClockOverride(kStepDt, true);
    octarine::particles::StepWithClocks(world, 0.0F, 0.0F, &ThreadPool::Instance());
    world.SetStudioPreviewClockOverride(0.0F, true);
    return;
  }
  if (state.previewPaused) {
    world.SetStudioPreviewClockOverride(0.0F, true);
    return;
  }
  const float frameDt = std::clamp(ImGui::GetIO().DeltaTime, 0.0F, 0.1F);
  const float studioDt = frameDt * state.timeScale;
  AdvanceStudioEmission(world, state, ox, oy, studioDt);
  world.SetStudioPreviewClockOverride(studioDt, true);
}

void DrawWorldCircleGizmo(ImDrawList* drawList, const float wx, const float wy, const float radius,
                          const octarine::Rect& camView, const ViewportInfo& vp, const ImU32 color,
                          const float thickness) {
  if (radius <= 0.0F || camView.w <= 0.0F || camView.h <= 0.0F) {
    return;
  }
  const ImVec2 center = WorldToScreen(wx, wy, camView, vp);
  const float scale = (vp.width / camView.w + vp.height / camView.h) * 0.5F;
  drawList->AddCircle(center, radius * scale, color, 48, thickness);
}

void DrawEmissionShapeGizmo(ImDrawList* drawList, const octarine::particles::EmitterLayerDef& layer, const float ox,
                            const float oy, const octarine::Rect& camView, const ViewportInfo& vp) {
  constexpr ImU32 kShapeCol = IM_COL32(255, 210, 75, 220);
  constexpr ImU32 kInnerCol = IM_COL32(255, 160, 60, 170);
  const ImVec2 center = WorldToScreen(ox, oy, camView, vp);
  drawList->AddLine(ImVec2(center.x - 7.0F, center.y), ImVec2(center.x + 7.0F, center.y), kShapeCol, 1.5F);
  drawList->AddLine(ImVec2(center.x, center.y - 7.0F), ImVec2(center.x, center.y + 7.0F), kShapeCol, 1.5F);

  switch (layer.shapeType) {
    case octarine::particles::EmitShapeType::Circle:
      DrawWorldCircleGizmo(drawList, ox, oy, layer.shapeRadius, camView, vp, kShapeCol, 1.5F);
      break;
    case octarine::particles::EmitShapeType::Ring:
      DrawWorldCircleGizmo(drawList, ox, oy, layer.shapeRadius, camView, vp, kShapeCol, 1.5F);
      DrawWorldCircleGizmo(drawList, ox, oy, layer.shapeInnerRadius, camView, vp, kInnerCol, 1.2F);
      break;
    case octarine::particles::EmitShapeType::Box: {
      const float hw = layer.shapeWidth * 0.5F;
      const float hh = layer.shapeHeight * 0.5F;
      drawList->AddRect(WorldToScreen(ox - hw, oy - hh, camView, vp), WorldToScreen(ox + hw, oy + hh, camView, vp),
                        kShapeCol, 0.0F, 0, 1.5F);
      break;
    }
    case octarine::particles::EmitShapeType::Line: {
      const float hw = layer.shapeWidth * 0.5F;
      drawList->AddLine(WorldToScreen(ox - hw, oy, camView, vp), WorldToScreen(ox + hw, oy, camView, vp), kShapeCol,
                        2.0F);
      break;
    }
    case octarine::particles::EmitShapeType::Cone: {
      const float len = std::max(layer.shapeRadius, 48.0F);
      const float sp = layer.shapeAngleSpread;
      drawList->AddLine(center, WorldToScreen(ox + (std::cos(sp) * len), oy + (std::sin(sp) * len), camView, vp),
                        kShapeCol, 1.5F);
      drawList->AddLine(center, WorldToScreen(ox + (std::cos(-sp) * len), oy + (std::sin(-sp) * len), camView, vp),
                        kShapeCol, 1.5F);
      break;
    }
    case octarine::particles::EmitShapeType::Point:
    default:
      break;
  }
}

void DrawAttractorsGizmo(ImDrawList* drawList, const octarine::particles::ParticleWorld& world,
                         const octarine::Rect& camView, const ViewportInfo& vp) {
  for (const auto& slot : world.Attractors()) {
    if (!slot.inUse || !slot.enabled) {
      continue;
    }
    const ImU32 col = (slot.strength >= 0.0F) ? IM_COL32(75, 225, 255, 200) : IM_COL32(255, 130, 80, 200);
    const ImVec2 c = WorldToScreen(slot.x, slot.y, camView, vp);
    drawList->AddCircleFilled(c, 4.0F, col);
    if (slot.radius > 0.0F) {
      DrawWorldCircleGizmo(drawList, slot.x, slot.y, slot.radius, camView, vp, col, 1.25F);
    }
    if (slot.killRadiusSq > 0.0F) {
      DrawWorldCircleGizmo(drawList, slot.x, slot.y, std::sqrt(slot.killRadiusSq), camView, vp,
                           IM_COL32(255, 68, 68, 220), 1.5F);
    }
  }
}

void HandleAltClickOriginPick(ParticleStudioState& state, const octarine::Rect& camView,
                              const ViewportInfo& vp) noexcept {
  if (state.originMode != PreviewOriginMode::WorldClick) {
    return;
  }
  const ImGuiIO& io = ImGui::GetIO();
  if (!io.KeyAlt || io.WantCaptureMouse || !ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
    return;
  }
  const ImVec2 m = io.MousePos;
  if (m.x < vp.x || m.x > vp.x + vp.width || m.y < vp.y || m.y > vp.y + vp.height) {
    return;
  }
  const float nx = (m.x - vp.x) / std::max(1.0F, vp.width);
  const float ny = (m.y - vp.y) / std::max(1.0F, vp.height);
  state.worldOriginX = camView.x + (nx * camView.w);
  state.worldOriginY = camView.y + (ny * camView.h);
  state.worldOriginInitialized = true;
}

[[nodiscard]] float ConsumeStudioStepDt(ParticleStudioState& state, const float frameDt) noexcept {
  if (state.pendingStep) {
    state.pendingStep = false;
    return kStepDt;
  }
  if (state.previewPaused) {
    return 0.0F;
  }
  return std::clamp(frameDt, 0.0F, 0.1F) * state.timeScale;
}

[[nodiscard]] octarine::particles::EffectId FindFirstValidEffect(
    const octarine::particles::ParticleEffectRegistry& effects) noexcept {
  const std::uint32_t total = effects.EffectCount();
  for (std::uint32_t idx = 1U; idx <= total; ++idx) {
    const octarine::particles::EffectId id{idx};
    if (effects.GetEffect(id) != nullptr) {
      return id;
    }
  }
  return octarine::particles::EffectId{};
}

}  // namespace

void CleanupParticleStudioPreview(Registry& registry) {
  if (auto* state = registry.TryGet<ParticleStudioState>(); state != nullptr && state->wasOpen) {
    CleanupStudioPreviewOnClose(registry, *state);
  }
}

void OpenParticleStudioForEffect(Registry& registry, const octarine::particles::EffectId effectId,
                                 const Entity targetEntity) {
  auto& state = EnsureStudioState(registry);
  if (effectId.IsValid()) {
    state.selectedEffectId = effectId;
    state.selectedLayerIdx = 0U;
  }
  if (targetEntity.id != kInvalidEntityID && registry.IsAlive(targetEntity)) {
    state.targetEntity = targetEntity;
    state.originMode = PreviewOriginMode::SelectedEntity;
  }
  if (auto* debugReg = registry.TryGet<DebugMenuRegistry>()) {
    debugReg->SetPanelOpen(kPanelId, true);
  }
  if (auto* cfg = registry.TryGet<GameConfig>()) {
    cfg->GetEngineOptions().showDebugGUI = true;
  }
  state.wasOpen = true;
}

void DrawParticleInspectorPanel(Registry& registry) {
  auto& world = octarine::particles::ParticleWorld::Ensure(registry);
  auto& state = EnsureStudioState(registry);
  state.wasOpen = true;

  if (world.Effects().GetEffect(state.selectedEffectId) == nullptr) {
    state.selectedEffectId = FindFirstValidEffect(world.Effects());
    state.selectedLayerIdx = 0U;
  }
  if (state.previewHandle.IsValid() && !world.IsAlive(state.previewHandle)) {
    state.previewHandle = octarine::particles::ParticleHandle{};
    state.previewEmitAcc.fill(0.0F);
    state.previewElapsed = 0.0F;
    state.loopTimer = 0.0F;
  }

  DrawTransportBar(registry, world, state);
  DrawPolicyAndTelemetryStrip(world, state);
  ImGui::Separator();

  const float leftWidth = 210.0F;
  if (ImGui::BeginChild("##studio_left", ImVec2(leftWidth, 0.0F), false)) {
    DrawEffectBrowserPane(registry, world, state);
  }
  ImGui::EndChild();
  ImGui::SameLine();
  if (ImGui::BeginChild("##studio_right", ImVec2(0.0F, 0.0F), false)) {
    DrawInspectorPane(registry, world, state);
  }
  ImGui::EndChild();

  DrawNewEffectPopup(registry, world, state);
  DriveLiveUnpausedPreview(registry, world, state);
}

void DrawParticleStudioGizmos(Registry& registry) {
  auto* state = registry.TryGet<ParticleStudioState>();
  if (state == nullptr) {
    return;
  }
  const auto* debugReg = registry.TryGet<DebugMenuRegistry>();
  if (debugReg == nullptr || !debugReg->IsPanelOpen(kPanelId)) {
    if (state->wasOpen) {
      CleanupStudioPreviewOnClose(registry, *state);
    }
    return;
  }

  const auto* vp = registry.TryGet<ViewportInfo>();
  if (vp == nullptr || vp->width <= 0.0F || vp->height <= 0.0F) {
    return;
  }
  const octarine::Rect camView = ResolveCameraRect(registry, vp);
  HandleAltClickOriginPick(*state, camView, *vp);
  if (!state->drawGizmos) {
    return;
  }

  const auto* world = registry.TryGet<octarine::particles::ParticleWorld>();
  if (world == nullptr) {
    return;
  }
  ImDrawList* drawList = ImGui::GetBackgroundDrawList();
  DrawAttractorsGizmo(drawList, *world, camView, *vp);

  const auto* eff = world->Effects().GetEffect(state->selectedEffectId);
  if (eff == nullptr || eff->layerCount == 0U) {
    return;
  }
  const std::uint32_t layerIdx = std::min(state->selectedLayerIdx, eff->layerCount - 1U);
  float ox = 0.0F;
  float oy = 0.0F;
  ResolvePreviewOrigin(registry, *state, ox, oy);
  DrawEmissionShapeGizmo(drawList, eff->layers[layerIdx], ox, oy, camView, *vp);
}

bool TickPausedParticleStudioPreview(Registry& registry, const float frameDt) {
  auto* state = registry.TryGet<ParticleStudioState>();
  if (state == nullptr) {
    return false;
  }
  const auto* cfg = registry.TryGet<GameConfig>();
  const bool debugGuiHidden = (cfg != nullptr && !cfg->GetEngineOptions().showDebugGUI);
  const auto* debugReg = registry.TryGet<DebugMenuRegistry>();
  if (debugGuiHidden || debugReg == nullptr || !debugReg->IsPanelOpen(kPanelId)) {
    if (state->wasOpen) {
      CleanupStudioPreviewOnClose(registry, *state);
    }
    return false;
  }
  auto* world = registry.TryGet<octarine::particles::ParticleWorld>();
  if (world == nullptr) {
    return false;
  }

  float ox = 0.0F;
  float oy = 0.0F;
  ResolvePreviewOrigin(registry, *state, ox, oy);

  if (state->pendingBurst) {
    state->pendingBurst = false;
    EmitStudioBurst(*world, *state, ox, oy);
  }

  const float studioDt = ConsumeStudioStepDt(*state, frameDt);
  const bool hasPreview = HasActiveStudioParticles(*world, *state);
  const bool shouldStep = (studioDt > 0.0F) && (hasPreview || state->loopEnabled || state->previewHandle.IsValid());
  if (!shouldStep && !hasPreview) {
    return false;
  }

  auto* assets = ResolveAssetManager(registry);
  auto* materials = ResolveMaterialRegistry(registry);
  world->RefreshTextures(assets);
  world->RefreshMaterials(materials);

  if (shouldStep) {
    AdvanceStudioEmission(*world, *state, ox, oy, studioDt);
    world->SetStudioPreviewClockOverride(studioDt, true);
    octarine::particles::StepWithClocks(*world, 0.0F, 0.0F, &ThreadPool::Instance());
    world->SetStudioPreviewClockOverride(0.0F, false);
  }

  if (auto* renderQueue = registry.TryGet<RenderQueue>()) {
    const bool isGpu = (materials != nullptr) && materials->IsGpuSupported();
    octarine::particles::RenderParticleWorld(*world, registry, *renderQueue, isGpu);
  }
  return true;
}

}  // namespace octarine::debug

#endif  // defined(OCTARINE_WITH_IMGUI) && !defined(OCTARINE_SHIPPED)
