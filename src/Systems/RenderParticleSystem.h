#pragma once

#include "ECS/Registry.h"

// Presentation-phase bulk system delegating to ParticleWorld v2 zero-copy batch rendering.
class RenderParticleSystem {
 public:
  void operator()(const ContextFacade& context) const;
};
