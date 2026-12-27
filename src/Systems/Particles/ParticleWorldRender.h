#pragma once

#include "Systems/Particles/ParticleWorld.h"

class Registry;
class RenderQueue;

namespace octarine::particles {

// Expands visible ParticleWorld v2 blocks into the bounded SDL_Vertex scratch arena and submits
// coalesced PARTICLE_BATCH commands to RenderQueue (zero-copy, multi-chunk safe, 3-tier fallback).
void RenderParticleWorld(ParticleWorld& world, Registry& registry, RenderQueue& renderQueue, bool rendererIsGpu);

}  // namespace octarine::particles
