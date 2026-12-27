#include "Systems/RenderParticleSystem.h"

#include "Game/EngineContext.h"
#include "Renderer/MaterialRegistry.h"
#include "Renderer/RenderQueue.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/Particles/ParticleWorldRender.h"

void RenderParticleSystem::operator()(const ContextFacade& context) const {
  Registry* registry = context.GetRegistry();
  if (registry == nullptr) {
    return;
  }
  auto* world = registry->TryGet<octarine::particles::ParticleWorld>();
  auto* renderQueue = registry->TryGet<RenderQueue>();
  if (world == nullptr || renderQueue == nullptr) {
    return;
  }

  const MaterialRegistry* materials = registry->TryGet<MaterialRegistry>();
  if (materials == nullptr) {
    if (const auto* ectx = registry->TryGet<EngineContext>()) {
      materials = ectx->materials;
    }
  }
  const bool rendererIsGpu = (materials != nullptr) && materials->IsGpuSupported();
  octarine::particles::RenderParticleWorld(*world, *registry, *renderQueue, rendererIsGpu);
}
