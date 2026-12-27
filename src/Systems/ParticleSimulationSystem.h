#pragma once

#include "ECS/Registry.h"

// Presentation-phase bulk system delegating to ParticleWorld v2 simulation.
class ParticleSimulationSystem {
 public:
  void operator()(const ContextFacade& context) const;
};
