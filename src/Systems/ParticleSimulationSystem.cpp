#include "Systems/ParticleSimulationSystem.h"

#include "AssetManager/AssetManager.h"
#include "Game/EngineContext.h"
#include "Renderer/MaterialRegistry.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/Particles/ParticleWorldSim.h"

void ParticleSimulationSystem::operator()(const ContextFacade& context) const {
  Registry* registry = context.GetRegistry();
  if (registry == nullptr) {
    return;
  }
  auto& world = octarine::particles::ParticleWorld::Ensure(*registry);
  auto* assets = registry->TryGet<AssetManager>();
  auto* materials = registry->TryGet<MaterialRegistry>();
  if (const auto* ectx = registry->TryGet<EngineContext>()) {
    if (assets == nullptr) {
      assets = ectx->assets;
    }
    if (materials == nullptr) {
      materials = ectx->materials;
    }
  }
  octarine::particles::StepParticleWorld(world, *registry, assets, materials, context);
}
