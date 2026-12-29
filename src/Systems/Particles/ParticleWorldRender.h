#pragma once

#include <SDL3/SDL_render.h>

#include <cstddef>
#include <cstdint>
#include <vector>

#include "General/BlendMode.h"
#include "General/Rect.h"
#include "Renderer/RenderKey.h"
#include "Systems/Particles/ParticleWorld.h"

class Registry;
class RenderQueue;

namespace octarine::particles {

struct ParticleRenderViewport {
  octarine::Rect camRect{0.0F, 0.0F, 1280.0F, 720.0F};
  float zoom = 1.0F;
  float winW = 1280.0F;
  float winH = 720.0F;
};

struct ParticleLayerYSort {
  bool enabled = true;
  float bandPx = RenderKey::kDefaultYBandPx;
};

using LayerYSortLookupFn = ParticleLayerYSort (*)(const void* userData, std::uint32_t layer) noexcept;
using TextureLookupFn = SDL_Texture* (*)(const void* userData, std::uint32_t textureSlot) noexcept;

struct ParticleRenderOptions {
  ParticleRenderViewport viewport{};
  LayerYSortLookupFn layerYSortFn = nullptr;
  const void* layerYSortUserData = nullptr;
  TextureLookupFn textureLookupFn = nullptr;
  const void* textureLookupUserData = nullptr;
  bool rendererIsGpu = false;
};

// Pure-CPU staged geometry batch referencing a slice of a staged SDL_Vertex buffer and a shared
// 0-based sequential quad index buffer (ready for SDL_RenderGeometry submission or headless inspection).
struct StagedParticleBatch {
  SDL_Texture* texture = nullptr;
  std::int64_t depthBand = 0LL;
  float sortDepth = 0.0F;
  std::int32_t renderLayer = 0;
  std::uint8_t materialId = 0U;
  BlendMode blendMode = BlendMode::Blend;
  std::uint8_t clipId = 0U;
  std::size_t firstVertex = 0U;
  std::size_t vertexCount = 0U;
  std::size_t indexCount = 0U;
  const int* indices = nullptr;
};

// Reusable pure-CPU staging buffer populated without touching Registry, RenderQueue, SDL_Renderer,
// or SDL timing APIs.
struct ParticleRenderStaging {
  std::vector<SDL_Vertex> vertices{};
  std::vector<StagedParticleBatch> batches{};
  std::vector<ParticleWorld::RenderBlockRef> blockRefs{};
  std::size_t vertexCount = 0U;
  std::uint32_t droppedQuads = 0U;

  void ResetCapacity(const std::size_t maxVertices) {
    vertices.resize(maxVertices);
    ClearFrame();
  }

  void ClearFrame() noexcept {
    batches.clear();
    blockRefs.clear();
    vertexCount = 0U;
    droppedQuads = 0U;
  }
};

struct ParticleStagingStats {
  std::size_t vertexCount = 0U;
  std::uint32_t batchCount = 0U;
  std::uint32_t droppedQuads = 0U;
};

using ParticleBatchEmitFn = void (*)(void* userData, const StagedParticleBatch& batch);

// Low-level zero-copy pure-CPU staging builder writing quad/ring SDL_Vertex data into
// [vertexBuf, vertexBuf + maxVertices) and reporting each coalesced batch to `emitBatch`.
ParticleStagingStats BuildParticleVertices(const ParticleWorld& world, const ParticleRenderOptions& options,
                                           SDL_Vertex* vertexBuf, std::size_t maxVertices,
                                           std::vector<ParticleWorld::RenderBlockRef>& blockRefsScratch,
                                           ParticleBatchEmitFn emitBatch, void* emitUserData);

// Pure-CPU vertex & batch staging builder populating a caller-provided reusable ParticleRenderStaging.
// If staging.vertices is empty, it is sized to world.MaxVertexQuads() * 4 vertices.
void BuildParticleRenderStaging(const ParticleWorld& world, const ParticleRenderOptions& options,
                                ParticleRenderStaging& staging);

// Thin submission wrapper converting a pure-CPU ParticleRenderStaging into RenderQueue PARTICLE_BATCH commands.
std::uint32_t SubmitStagedParticleBatches(const ParticleRenderStaging& staging, RenderQueue& renderQueue) noexcept;

// Expands visible ParticleWorld v2 blocks into the bounded SDL_Vertex scratch arena and submits
// coalesced PARTICLE_BATCH commands to RenderQueue (zero-copy, multi-chunk safe, 3-tier fallback).
void RenderParticleWorld(ParticleWorld& world, Registry& registry, RenderQueue& renderQueue, bool rendererIsGpu);

}  // namespace octarine::particles
