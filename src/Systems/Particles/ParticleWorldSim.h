#pragma once

#include "Systems/Particles/ParticleWorld.h"

class AssetManager;
class ContextFacade;
class MaterialRegistry;
class Registry;
class ThreadPool;

namespace octarine::particles {

// Steps ParticleWorld using the engine's 144Hz-safe clock contract:
// - EmitterClock::Sim uses FrameTimingState::simClockDt (zero when paused or in hitstop).
// - EmitterClock::Unscaled uses FrameTimingState::frameDt (or studio preview override).
void StepParticleWorld(ParticleWorld& world, Registry& registry, AssetManager* assets, MaterialRegistry* materials,
                       const ContextFacade& context);

// Directly steps ParticleWorld with explicit simulation and unscaled clocks (unit-testable).
void StepWithClocks(ParticleWorld& world, float simDt, float unscaledDt, ThreadPool* pool = nullptr);

}  // namespace octarine::particles
