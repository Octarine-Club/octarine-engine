#pragma once

#include "ECS/Registry.h"

// Presentation-phase bulk system that submits active ParticlePool SoA particles
// directly to RenderQueue with frustum culling and zero per-frame heap allocations.
class RenderParticleSystem {
 public:
  void operator()(const ContextFacade& context) const;
};
