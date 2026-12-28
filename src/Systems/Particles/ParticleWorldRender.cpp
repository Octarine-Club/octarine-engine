#include "Systems/Particles/ParticleWorldRender.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "Components/CameraComponents.h"
#include "ECS/Registry.h"
#include "Game/GameConfig.h"
#include "Renderer/RenderKey.h"
#include "Renderer/RenderQueue.h"

namespace octarine::particles {

namespace {

constexpr float kMinVisibleSizePx = 0.01F;
constexpr float kMinAlpha = 0.001F;
constexpr float kSqrtTwo = 1.4142136F;
constexpr float kMinSpeedSq = 1e-6F;
constexpr float kShadowAspect = 0.5F;
constexpr float kShadowHeightFalloff = 0.01F;
constexpr std::size_t kRingSegments = 16U;
constexpr float kRingInnerRatio = 0.80F;
constexpr float kRingMinRimPx = 1.75F;
constexpr float kTwoPi = 6.28318530717958647692F;
constexpr UvRect kUnitUv{0.0F, 0.0F, 1.0F, 1.0F};

struct RingUnitCircle {
  std::array<float, kRingSegments + 1U> cosVal{};
  std::array<float, kRingSegments + 1U> sinVal{};

  RingUnitCircle() noexcept {
    constexpr float kStep = kTwoPi / static_cast<float>(kRingSegments);
    for (std::size_t i = 0U; i < kRingSegments; ++i) {
      const float theta = static_cast<float>(i) * kStep;
      cosVal[i] = std::cos(theta);
      sinVal[i] = std::sin(theta);
    }
    cosVal[kRingSegments] = cosVal[0];
    sinVal[kRingSegments] = sinVal[0];
  }
};

[[nodiscard]] const RingUnitCircle& GetRingUnitCircle() noexcept {
  static const RingUnitCircle kUnitCircle{};
  return kUnitCircle;
}

struct RenderViewport {
  octarine::Rect camRect{0.0F, 0.0F, 1280.0F, 720.0F};
  float zoom = 1.0F;
  float winW = 1280.0F;
  float winH = 720.0F;
};

struct BatchGroupKey {
  SDL_Texture* texture = nullptr;
  std::int64_t depthBand = 0LL;
  float sortDepth = 0.0F;
  std::int32_t renderLayer = 0;
  std::uint8_t materialId = 0U;
  BlendMode blendMode = BlendMode::Blend;
  std::uint8_t clipId = 0U;

  [[nodiscard]] bool SameBatch(const BatchGroupKey& other) const noexcept {
    return renderLayer == other.renderLayer && depthBand == other.depthBand && materialId == other.materialId &&
           blendMode == other.blendMode && texture == other.texture && clipId == other.clipId;
  }
};

[[nodiscard]] RenderViewport ResolveRenderViewport(const Registry& registry) noexcept {
  RenderViewport vp{};
  if (const auto* camera = registry.TryGet<CameraComponent>()) {
    vp.camRect = camera->viewport;
    vp.zoom = (camera->zoom > 0.001F) ? camera->zoom : 1.0F;
  }
  vp.winW = vp.camRect.w;
  vp.winH = vp.camRect.h;
  if (const auto* cfg = registry.TryGet<GameConfig>()) {
    vp.winW = static_cast<float>(cfg->windowWidth);
    vp.winH = static_cast<float>(cfg->windowHeight);
  }
  return vp;
}

[[nodiscard]] std::int64_t QuantizeYBand(const float depth, const RenderQueue::LayerYSortConfig& ySort) noexcept {
  if (!ySort.enabled || ySort.bandPx <= 0.0F || !std::isfinite(depth)) {
    return 0LL;
  }
  const double bandFloor = std::floor(static_cast<double>(depth) / static_cast<double>(ySort.bandPx));
  constexpr double kMinBand = -65536.0;
  constexpr double kMaxBand = 65535.0;
  return static_cast<std::int64_t>(std::clamp(bandFloor, kMinBand, kMaxBand));
}

[[nodiscard]] BlendMode ResolveEffectiveBlend(const EmitterLayerDef& layer, const bool reducedFlash) noexcept {
  if (reducedFlash && layer.reducedFlash.hasBlendOverride) {
    return layer.reducedFlash.blendOverride;
  }
  return layer.blendMode;
}

[[nodiscard]] UvRect ResolveParticleUv(const EmitterLayerDef& layer, const float t, const float invLife,
                                       const std::uint8_t startFrame, const bool hasTexture) noexcept {
  if (!hasTexture) {
    return kUnitUv;
  }
  const std::uint16_t frameCount =
      std::min<std::uint16_t>(layer.uvFrameCount, static_cast<std::uint16_t>(kMaxFlipbookFrames));
  if (frameCount <= 1U) {
    return (frameCount == 1U) ? layer.uvFrames[0] : kUnitUv;
  }
  std::uint32_t rawFrame = 0U;
  if (layer.flipbookFps > 0.0F && invLife > 0.0F && std::isfinite(t)) {
    const double frameVal = (static_cast<double>(std::max(0.0F, t)) / static_cast<double>(invLife)) *
                            static_cast<double>(layer.flipbookFps);
    const double clampedFrame = std::isfinite(frameVal) ? std::clamp(frameVal, 0.0, 1e9) : 0.0;
    rawFrame = static_cast<std::uint32_t>(clampedFrame) + startFrame;
  } else {
    const float clampedT = (t > 0.0F) ? ((t < 0.9999F) ? t : 0.9999F) : 0.0F;
    rawFrame = static_cast<std::uint32_t>(clampedT * static_cast<float>(frameCount)) + startFrame;
  }
  const std::uint32_t idx =
      layer.flipbookLoop ? (rawFrame % frameCount) : std::min<std::uint32_t>(rawFrame, frameCount - 1U);
  return layer.uvFrames[idx];
}

[[nodiscard]] SDL_FColor ComputeParticleColor(const EmitterLayerDef& layer, const SDL_FColor blockTint, const float t,
                                              const float seed01, const float vx, const float vy,
                                              const float rfAlphaScale, const bool useShaderData) noexcept {
  const SDL_FColor lutCol = layer.colorLut.Sample(t);
  const float alpha = std::clamp(lutCol.a * blockTint.a * rfAlphaScale, 0.0F, 1.0F);
  if (useShaderData) {
    const float speed = std::sqrt((vx * vx) + (vy * vy));
    const float invRef = 1.0F / std::max(layer.shaderSpeedRef, 0.001F);
    const float speedNorm = std::clamp(speed * invRef, 0.0F, 1.0F);
    return SDL_FColor{std::clamp(t, 0.0F, 1.0F), seed01, speedNorm, alpha};
  }
  return SDL_FColor{
      std::clamp(lutCol.r * blockTint.r, 0.0F, 1.0F),
      std::clamp(lutCol.g * blockTint.g, 0.0F, 1.0F),
      std::clamp(lutCol.b * blockTint.b, 0.0F, 1.0F),
      alpha,
  };
}

inline void WriteQuadVertices(SDL_Vertex* dst, const float cx, const float cy, const float ax, const float ay,
                              const float bx, const float by, const SDL_FColor color, const UvRect uv) noexcept {
  dst[0].position = SDL_FPoint{cx - ax - bx, cy - ay - by};
  dst[0].color = color;
  dst[0].tex_coord = SDL_FPoint{uv.u0, uv.v0};

  dst[1].position = SDL_FPoint{cx + ax - bx, cy + ay - by};
  dst[1].color = color;
  dst[1].tex_coord = SDL_FPoint{uv.u1, uv.v0};

  dst[2].position = SDL_FPoint{cx + ax + bx, cy + ay + by};
  dst[2].color = color;
  dst[2].tex_coord = SDL_FPoint{uv.u1, uv.v1};

  dst[3].position = SDL_FPoint{cx - ax + bx, cy - ay + by};
  dst[3].color = color;
  dst[3].tex_coord = SDL_FPoint{uv.u0, uv.v1};
}

// Clean internal draw flush seam for optional future Tier-1 SDL_GPU instancing.
void FlushParticleBatch(RenderQueue& renderQueue, const ParticleWorld& world, const BatchGroupKey& key,
                        const std::size_t startVert, const std::size_t vertCount,
                        std::uint32_t& batchCountOut) noexcept {
  if (vertCount == 0U || (vertCount % 4U) != 0U) {
    return;
  }
  const auto layer = static_cast<unsigned int>(std::max(0, key.renderLayer));
  // Pass texture pointer as batchKey and assign cmd.texture explicitly.
  ParticleBatchCommand& cmd =
      renderQueue.EmplaceParticleBatch(layer, key.sortDepth, key.texture, key.blendMode, key.clipId, key.materialId);
  cmd.vertices = world.VertexScratch().data() + startVert;
  cmd.indices = ParticleWorld::SharedQuadIndices().data();
  cmd.texture = key.texture;
  cmd.vertexCount = static_cast<int>(vertCount);
  // Always pass logical total index count ((vertexCount / 4) * 6); DrawParticleBatch chunks > 60k verts.
  cmd.indexCount = static_cast<int>((vertCount / 4U) * 6U);
  cmd.blendMode = octarine::ToSdlBlendMode(key.blendMode);
  ++batchCountOut;
}

[[nodiscard]] bool CompareRenderBlockRefs(const ParticleWorld::RenderBlockRef& a,
                                          const ParticleWorld::RenderBlockRef& b) noexcept {
  if (a.renderLayer != b.renderLayer) return a.renderLayer < b.renderLayer;
  if (a.depthBand != b.depthBand) return a.depthBand < b.depthBand;
  if (a.isShadowOnly != b.isShadowOnly) return a.isShadowOnly;
  if (a.materialId != b.materialId) return a.materialId < b.materialId;
  if (a.effectiveBlend != b.effectiveBlend) return a.effectiveBlend < b.effectiveBlend;
  if (a.texture != b.texture) return a.texture < b.texture;
  return a.clipId < b.clipId;
}

[[nodiscard]] ParticleWorld::RenderBlockRef BuildShadowBlockRef(const RenderQueue& renderQueue,
                                                                const ParticleWorld::BlockHeader& hdr,
                                                                const std::uint16_t blockIdx,
                                                                const std::int32_t shadowLayer) noexcept {
  const auto unsignedShadowLayer = static_cast<unsigned int>(shadowLayer);
  const RenderQueue::LayerYSortConfig shadowYSort = renderQueue.GetLayerYSort(unsignedShadowLayer);
  const float shadowRepY = shadowYSort.enabled ? hdr.sortAnchorY : 0.0F;

  ParticleWorld::RenderBlockRef out{};
  out.texture = nullptr;
  out.depthBand = shadowYSort.enabled ? QuantizeYBand(shadowRepY, shadowYSort) : 0LL;
  out.sortDepth = shadowYSort.enabled ? shadowRepY : 0.0F;
  out.renderLayer = shadowLayer;
  out.blockIdx = blockIdx;
  out.materialId = 0U;
  out.effectiveBlend = BlendMode::Blend;
  out.clipId = hdr.clipId;
  out.isShadowOnly = true;
  return out;
}

[[nodiscard]] bool TryBuildBlockRefs(const ParticleWorld& world, const RenderQueue& renderQueue,
                                     const std::uint16_t blockIdx, const bool reducedFlash,
                                     ParticleWorld::RenderBlockRef& outBodyRef,
                                     ParticleWorld::RenderBlockRef& outShadowRef, bool& hasSeparateShadowRef) noexcept {
  hasSeparateShadowRef = false;
  const ParticleWorld::BlockHeader& hdr = world.Headers()[blockIdx];
  if (hdr.count == 0U) {
    return false;
  }
  const ParticleEffectDef* effect = world.Effects().GetEffect(hdr.effectId);
  if (effect == nullptr || hdr.layerIdx >= effect->layerCount) {
    return false;
  }
  const EmitterLayerDef& layer = effect->layers[hdr.layerIdx];
  if (!layer.IsActive() || (reducedFlash && layer.reducedFlash.disableLayer)) {
    return false;
  }

  const auto unsignedLayer = static_cast<unsigned int>(std::max(0, hdr.renderLayer));
  const RenderQueue::LayerYSortConfig ySort = renderQueue.GetLayerYSort(unsignedLayer);
  const float repY = ySort.enabled ? hdr.sortAnchorY : 0.0F;
  const auto* texSlot = (layer.textureSlot != 0U) ? world.GetTextureSlot(layer.textureSlot) : nullptr;

  outBodyRef = ParticleWorld::RenderBlockRef{};
  outBodyRef.texture = (texSlot != nullptr) ? texSlot->texture : nullptr;
  outBodyRef.depthBand = ySort.enabled ? QuantizeYBand(repY, ySort) : 0LL;
  outBodyRef.sortDepth = ySort.enabled ? repY : 0.0F;
  outBodyRef.renderLayer = hdr.renderLayer;
  outBodyRef.blockIdx = blockIdx;
  outBodyRef.materialId = layer.materialId;
  outBodyRef.effectiveBlend = ResolveEffectiveBlend(layer, reducedFlash);
  outBodyRef.clipId = hdr.clipId;

  const bool splitShadowLayer = (hdr.heightBlockIdx != ParticleWorld::kInvalidBlock) && layer.drawShadow &&
                                (layer.shadowLayer >= 0) && (layer.shadowLayer != hdr.renderLayer);
  if (splitShadowLayer) {
    outShadowRef = BuildShadowBlockRef(renderQueue, hdr, blockIdx, layer.shadowLayer);
    outBodyRef.suppressInlineShadow = true;
    hasSeparateShadowRef = true;
  }
  return true;
}

void BuildSortedBlockRefs(ParticleWorld& world, const RenderQueue& renderQueue) {
  auto& refs = world.RenderBlockRefs();
  refs.clear();
  const bool reducedFlash = world.ReducedFlash();

  for (const std::uint16_t blockIdx : world.ActiveBlocks()) {
    ParticleWorld::RenderBlockRef bodyRef{};
    ParticleWorld::RenderBlockRef shadowRef{};
    bool hasSeparateShadowRef = false;
    if (TryBuildBlockRefs(world, renderQueue, blockIdx, reducedFlash, bodyRef, shadowRef, hasSeparateShadowRef)) {
      if (hasSeparateShadowRef) {
        refs.push_back(shadowRef);
      }
      refs.push_back(bodyRef);
    }
  }
  std::sort(refs.begin(), refs.end(), CompareRenderBlockRefs);
}

struct BlockEmitContext {
  const EmitterLayerDef* layer = nullptr;
  const ParticleWorld::BlockHeader* hdr = nullptr;
  const ParticleBlock2D* blk = nullptr;
  const ParticleBlockHeight* hBlk = nullptr;
  RenderViewport vp{};
  ParticleVisibilityFn visFn = nullptr;
  void* visUserData = nullptr;
  std::int32_t visLayer = 0;
  float rfAlphaScale = 1.0F;
  float rfSizeScale = 1.0F;
  bool useShaderData = false;
  bool hasTexture = false;
  bool drawShadow = false;
};

[[nodiscard]] bool IsOutsideFrustum(const float wx, const float wy, const float zOffset, const float halfExtent,
                                    const bool isFixed, const RenderViewport& vp) noexcept {
  if (!std::isfinite(wx) || !std::isfinite(wy) || !std::isfinite(zOffset) || !std::isfinite(halfExtent)) {
    return true;
  }
  const float viewX = isFixed ? 0.0F : vp.camRect.x;
  const float viewY = isFixed ? 0.0F : vp.camRect.y;
  const float viewMaxX = viewX + (isFixed ? vp.winW : vp.camRect.w);
  const float viewMaxY = viewY + (isFixed ? vp.winH : vp.camRect.h);
  const float topY = wy - zOffset - halfExtent;
  const float botY = wy + halfExtent;
  return (wx + halfExtent) < viewX || (wx - halfExtent) > viewMaxX || botY < viewY || topY > viewMaxY;
}

void ComputeQuadAxes(const EmitterLayerDef& layer, const float halfW, const float halfH, const float rot,
                     const float vx, const float vy, float& ax, float& ay, float& bx, float& by) noexcept {
  if (layer.renderMode == ParticleRenderMode::Stretched) {
    const float speedSq = (vx * vx) + (vy * vy);
    float fx = 1.0F;
    float fy = 0.0F;
    float speed = 0.0F;
    if (speedSq > kMinSpeedSq) {
      const float invLen = 1.0F / std::sqrt(speedSq);
      speed = speedSq * invLen;
      fx = vx * invLen;
      fy = vy * invLen;
    }
    const float maxStretch = std::max(layer.minStretch, layer.maxStretch);
    const float stretch = std::clamp(layer.minStretch + (speed * layer.stretchScale), layer.minStretch, maxStretch);
    const float halfLen = halfW * stretch;
    ax = fx * halfLen;
    ay = fy * halfLen;
    bx = -fy * halfH;
    by = fx * halfH;
    return;
  }
  if (rot == 0.0F) {
    ax = halfW;
    ay = 0.0F;
    bx = 0.0F;
    by = halfH;
    return;
  }
  const float c = std::cos(rot);
  const float s = std::sin(rot);
  ax = c * halfW;
  ay = s * halfW;
  bx = -s * halfH;
  by = c * halfH;
}

void EmitShadowQuad(ParticleWorld& world, const EmitterLayerDef& layer, const float screenX, const float screenGroundY,
                    const float halfScreenW, const float z, const float bodyAlpha, SDL_Vertex* verts,
                    std::size_t& vertWrite, const std::size_t maxVerts) noexcept {
  if (vertWrite + 4U > maxVerts) {
    world.IncrementDroppedQuads();
    return;
  }
  const float heightFactor = 1.0F / (1.0F + (std::max(0.0F, z) * kShadowHeightFalloff));
  const float shW = halfScreenW * layer.shadowScale * heightFactor;
  const float shH = shW * kShadowAspect;
  const SDL_FColor shCol{0.0F, 0.0F, 0.0F, std::clamp(layer.shadowAlpha * bodyAlpha * heightFactor, 0.0F, 1.0F)};
  WriteQuadVertices(verts + vertWrite, screenX, screenGroundY, shW, 0.0F, 0.0F, shH, shCol, kUnitUv);
  vertWrite += 4U;
}

[[nodiscard]] bool PrepareVisibleParticle(const BlockEmitContext& ctx, const std::uint16_t i, float& outHalfWorldW,
                                          float& outHalfWorldH, float& outZ, float& outZOffset) noexcept {
  const EmitterLayerDef& layer = *ctx.layer;
  const ParticleBlock2D& blk = *ctx.blk;
  const float t = blk.t[i];
  const std::uint32_t meta = blk.packedMeta[i];
  const float baseSize = layer.size.min + ((layer.size.max - layer.size.min) * UnpackSizeFrac(meta));
  const float size = baseSize * layer.sizeLut.Sample(t) * ctx.hdr->scale * ctx.rfSizeScale;
  if (!std::isfinite(size) || size <= kMinVisibleSizePx) {
    return false;
  }

  outZ = (ctx.hBlk != nullptr) ? ctx.hBlk->z[i] : 0.0F;
  outZOffset = outZ * layer.zScale;
  outHalfWorldW = size * 0.5F;
  outHalfWorldH = outHalfWorldW * std::max(0.05F, layer.aspectRatio);
  const float maxStretch = std::max(layer.minStretch, layer.maxStretch);
  const float cullExtent = std::max(outHalfWorldW, outHalfWorldH) *
                           ((layer.renderMode == ParticleRenderMode::Stretched) ? maxStretch : kSqrtTwo);
  const float wx = blk.x[i];
  const float wy = blk.y[i];
  if (IsOutsideFrustum(wx, wy, outZOffset, cullExtent, ctx.hdr->isFixed, ctx.vp)) {
    return false;
  }
  if (ctx.visFn != nullptr && !ctx.visFn(ctx.visUserData, wx, wy, ctx.visLayer)) {
    return false;
  }
  return true;
}

void EmitSingleParticleShadow(ParticleWorld& world, const BlockEmitContext& ctx, const std::uint16_t i,
                              SDL_Vertex* verts, std::size_t& vertWrite, const std::size_t maxVerts) noexcept {
  float halfWorldW = 0.0F;
  float halfWorldH = 0.0F;
  float z = 0.0F;
  float zOffset = 0.0F;
  if (!PrepareVisibleParticle(ctx, i, halfWorldW, halfWorldH, z, zOffset)) {
    return;
  }
  const EmitterLayerDef& layer = *ctx.layer;
  const ParticleBlock2D& blk = *ctx.blk;
  const float bodyAlpha =
      std::clamp(layer.colorLut.Sample(blk.t[i]).a * ctx.hdr->tint.a * ctx.rfAlphaScale, 0.0F, 1.0F);
  if (bodyAlpha <= kMinAlpha) {
    return;
  }

  const float zoom = ctx.hdr->isFixed ? 1.0F : ctx.vp.zoom;
  const float camX = ctx.hdr->isFixed ? 0.0F : ctx.vp.camRect.x;
  const float camY = ctx.hdr->isFixed ? 0.0F : ctx.vp.camRect.y;
  float screenX = (blk.x[i] - camX) * zoom;
  float screenGroundY = (blk.y[i] - camY) * zoom;
  if (layer.snapToPixel) {
    screenX = std::floor(screenX + 0.5F);
    screenGroundY = std::floor(screenGroundY + 0.5F);
  }
  EmitShadowQuad(world, layer, screenX, screenGroundY, halfWorldW * zoom, z, bodyAlpha, verts, vertWrite, maxVerts);
}

void EmitHollowRingVertices(ParticleWorld& world, const float cx, const float cy, const float halfW, const float halfH,
                            const float rot, const bool snapToPixel, const SDL_FColor color, SDL_Vertex* verts,
                            std::size_t& vertWrite, const std::size_t maxVerts) noexcept {
  constexpr std::size_t kRingVerts = kRingSegments * 4U;
  if (vertWrite + kRingVerts > maxVerts) {
    world.IncrementDroppedQuads(static_cast<std::uint32_t>(kRingSegments));
    return;
  }

  const float innerW = std::max(0.0F, std::min(halfW * kRingInnerRatio, halfW - kRingMinRimPx));
  const float innerH = std::max(0.0F, std::min(halfH * kRingInnerRatio, halfH - kRingMinRimPx));

  const float cr = (rot == 0.0F) ? 1.0F : std::cos(rot);
  const float sr = (rot == 0.0F) ? 0.0F : std::sin(rot);
  const float outerAx = cr * halfW;
  const float outerAy = sr * halfW;
  const float outerBx = -sr * halfH;
  const float outerBy = cr * halfH;
  const float innerAx = cr * innerW;
  const float innerAy = sr * innerW;
  const float innerBx = -sr * innerH;
  const float innerBy = cr * innerH;

  const RingUnitCircle& uc = GetRingUnitCircle();
  std::array<SDL_FPoint, kRingSegments + 1U> outerPts{};
  std::array<SDL_FPoint, kRingSegments + 1U> innerPts{};
  for (std::size_t k = 0U; k < kRingSegments; ++k) {
    const float c = uc.cosVal[k];
    const float s = uc.sinVal[k];
    float ox = cx + (c * outerAx) + (s * outerBx);
    float oy = cy + (c * outerAy) + (s * outerBy);
    float ix = cx + (c * innerAx) + (s * innerBx);
    float iy = cy + (c * innerAy) + (s * innerBy);
    if (snapToPixel) {
      ox = std::floor(ox + 0.5F);
      oy = std::floor(oy + 0.5F);
      ix = std::floor(ix + 0.5F);
      iy = std::floor(iy + 0.5F);
    }
    outerPts[k] = SDL_FPoint{ox, oy};
    innerPts[k] = SDL_FPoint{ix, iy};
  }
  outerPts[kRingSegments] = outerPts[0];
  innerPts[kRingSegments] = innerPts[0];

  for (std::size_t s = 0U; s < kRingSegments; ++s) {
    SDL_Vertex* dst = verts + vertWrite;
    dst[0].position = innerPts[s];
    dst[0].color = color;
    dst[0].tex_coord = SDL_FPoint{0.0F, 0.0F};

    dst[1].position = outerPts[s];
    dst[1].color = color;
    dst[1].tex_coord = SDL_FPoint{1.0F, 0.0F};

    dst[2].position = outerPts[s + 1U];
    dst[2].color = color;
    dst[2].tex_coord = SDL_FPoint{1.0F, 1.0F};

    dst[3].position = innerPts[s + 1U];
    dst[3].color = color;
    dst[3].tex_coord = SDL_FPoint{0.0F, 1.0F};
    vertWrite += 4U;
  }
}

void EmitSingleParticleBody(ParticleWorld& world, const BlockEmitContext& ctx, const std::uint16_t i, SDL_Vertex* verts,
                            std::size_t& vertWrite, const std::size_t maxVerts) noexcept {
  float halfWorldW = 0.0F;
  float halfWorldH = 0.0F;
  float z = 0.0F;
  float zOffset = 0.0F;
  if (!PrepareVisibleParticle(ctx, i, halfWorldW, halfWorldH, z, zOffset)) {
    return;
  }

  const EmitterLayerDef& layer = *ctx.layer;
  const ParticleBlock2D& blk = *ctx.blk;
  const float t = blk.t[i];
  const std::uint32_t meta = blk.packedMeta[i];
  const SDL_FColor color = ComputeParticleColor(layer, ctx.hdr->tint, t, UnpackSeed01(meta), blk.vx[i], blk.vy[i],
                                                ctx.rfAlphaScale, ctx.useShaderData);
  if (color.a <= kMinAlpha) {
    return;
  }

  const float zoom = ctx.hdr->isFixed ? 1.0F : ctx.vp.zoom;
  const float camX = ctx.hdr->isFixed ? 0.0F : ctx.vp.camRect.x;
  const float camY = ctx.hdr->isFixed ? 0.0F : ctx.vp.camRect.y;
  float screenX = (blk.x[i] - camX) * zoom;
  float screenBodyY = ((blk.y[i] - zOffset) - camY) * zoom;
  if (layer.snapToPixel) {
    screenX = std::floor(screenX + 0.5F);
    screenBodyY = std::floor(screenBodyY + 0.5F);
  }

  if (layer.renderMode == ParticleRenderMode::Ring && layer.materialId == 0U && !ctx.hasTexture) {
    EmitHollowRingVertices(world, screenX, screenBodyY, halfWorldW * zoom, halfWorldH * zoom, blk.rot[i],
                           layer.snapToPixel, color, verts, vertWrite, maxVerts);
    return;
  }

  if (vertWrite + 4U > maxVerts) {
    world.IncrementDroppedQuads();
    return;
  }

  const UvRect uv = ResolveParticleUv(layer, t, blk.invLife[i], UnpackFlipbookStart(meta), ctx.hasTexture);
  float ax = 0.0F;
  float ay = 0.0F;
  float bx = 0.0F;
  float by = 0.0F;
  ComputeQuadAxes(layer, halfWorldW * zoom, halfWorldH * zoom, blk.rot[i], blk.vx[i], blk.vy[i], ax, ay, bx, by);
  WriteQuadVertices(verts + vertWrite, screenX, screenBodyY, ax, ay, bx, by, color, uv);
  vertWrite += 4U;
}

[[nodiscard]] bool BuildBlockEmitContext(ParticleWorld& world, const ParticleWorld::RenderBlockRef& ref,
                                         const RenderViewport& vp, const bool rendererIsGpu,
                                         BlockEmitContext& outCtx) noexcept {
  const ParticleWorld::BlockHeader& hdr = world.Headers()[ref.blockIdx];
  const ParticleEffectDef* effect = world.Effects().GetEffect(hdr.effectId);
  if (effect == nullptr || hdr.layerIdx >= effect->layerCount) {
    return false;
  }
  const EmitterLayerDef& layer = effect->layers[hdr.layerIdx];
  const bool reducedFlash = world.ReducedFlash();

  outCtx = BlockEmitContext{};
  outCtx.layer = &layer;
  outCtx.hdr = &hdr;
  outCtx.blk = &world.Blocks2D()[ref.blockIdx];
  outCtx.hBlk =
      (hdr.heightBlockIdx != ParticleWorld::kInvalidBlock) ? &world.BlocksHeight()[hdr.heightBlockIdx] : nullptr;
  outCtx.vp = vp;
  outCtx.visFn = world.VisibilityPredicate();
  outCtx.visUserData = world.VisibilityUserData();
  outCtx.visLayer = ref.renderLayer;
  outCtx.rfAlphaScale = reducedFlash ? layer.reducedFlash.alphaScale : 1.0F;
  outCtx.rfSizeScale = reducedFlash ? layer.reducedFlash.sizeScale : 1.0F;
  outCtx.useShaderData =
      (layer.vertexColorMode == VertexColorMode::ShaderData) && rendererIsGpu && (ref.materialId != 0U);
  outCtx.hasTexture = (ref.texture != nullptr);
  outCtx.drawShadow = (outCtx.hBlk != nullptr) && layer.drawShadow;
  return true;
}

void EmitBlockToScratch(ParticleWorld& world, const ParticleWorld::RenderBlockRef& ref, const RenderViewport& vp,
                        const bool rendererIsGpu, const bool shadowsOnly, std::size_t& vertWrite) noexcept {
  BlockEmitContext ctx{};
  if (!BuildBlockEmitContext(world, ref, vp, rendererIsGpu, ctx)) {
    return;
  }
  if (shadowsOnly && !ctx.drawShadow) {
    return;
  }
  auto& scratch = world.VertexScratch();
  SDL_Vertex* verts = scratch.data();
  const std::size_t maxVerts = scratch.size();
  const std::uint16_t count = ctx.hdr->count;
  if (shadowsOnly) {
    for (std::uint16_t i = 0U; i < count; ++i) {
      EmitSingleParticleShadow(world, ctx, i, verts, vertWrite, maxVerts);
    }
    return;
  }
  for (std::uint16_t i = 0U; i < count; ++i) {
    EmitSingleParticleBody(world, ctx, i, verts, vertWrite, maxVerts);
  }
}

void EmitBatchGroup(ParticleWorld& world, RenderQueue& renderQueue,
                    const std::vector<ParticleWorld::RenderBlockRef>& refs, const std::size_t groupBegin,
                    const std::size_t groupEnd, const BatchGroupKey& key, const RenderViewport& vp,
                    const bool rendererIsGpu, std::size_t& vertWrite, std::uint32_t& batchCount) noexcept {
  std::size_t batchStartVert = vertWrite;
  for (std::size_t i = groupBegin; i < groupEnd; ++i) {
    if (refs[i].isShadowOnly || !refs[i].suppressInlineShadow) {
      EmitBlockToScratch(world, refs[i], vp, rendererIsGpu, true, vertWrite);
    }
  }

  // Shadows must render untextured with standard alpha blending and default shader; flush them
  // separately whenever the body batch uses a texture, custom shader, or non-Blend mode.
  const bool needsSeparateShadowPass =
      (key.texture != nullptr) || (key.materialId != 0U) || (key.blendMode != BlendMode::Blend);
  if (needsSeparateShadowPass && vertWrite > batchStartVert) {
    const BatchGroupKey shadowKey{nullptr, key.depthBand,    key.sortDepth, key.renderLayer,
                                  0U,      BlendMode::Blend, key.clipId};
    FlushParticleBatch(renderQueue, world, shadowKey, batchStartVert, vertWrite - batchStartVert, batchCount);
    batchStartVert = vertWrite;
  }

  for (std::size_t i = groupBegin; i < groupEnd; ++i) {
    if (!refs[i].isShadowOnly) {
      EmitBlockToScratch(world, refs[i], vp, rendererIsGpu, false, vertWrite);
    }
  }
  FlushParticleBatch(renderQueue, world, key, batchStartVert, vertWrite - batchStartVert, batchCount);
}

}  // namespace

void RenderParticleWorld(ParticleWorld& world, Registry& registry, RenderQueue& renderQueue, const bool rendererIsGpu) {
  const Uint64 startNs = SDL_GetTicksNS();
  std::uint32_t batchCount = 0U;

  world.EnsureVertexScratchCapacity();

  if (world.ActiveBlockCount() == 0U) {
    world.RecordRenderTelemetry(static_cast<double>(SDL_GetTicksNS() - startNs) * 1e-3, 0U);
    return;
  }

  const RenderViewport vp = ResolveRenderViewport(registry);
  BuildSortedBlockRefs(world, renderQueue);
  const auto& refs = world.RenderBlockRefs();
  if (refs.empty()) {
    world.RecordRenderTelemetry(static_cast<double>(SDL_GetTicksNS() - startNs) * 1e-3, 0U);
    return;
  }

  std::size_t vertWrite = 0U;
  std::size_t groupBegin = 0U;
  while (groupBegin < refs.size()) {
    const BatchGroupKey key{refs[groupBegin].texture,     refs[groupBegin].depthBand,  refs[groupBegin].sortDepth,
                            refs[groupBegin].renderLayer, refs[groupBegin].materialId, refs[groupBegin].effectiveBlend,
                            refs[groupBegin].clipId};
    std::size_t groupEnd = groupBegin + 1U;
    while (groupEnd < refs.size()) {
      const BatchGroupKey nextKey{refs[groupEnd].texture,     refs[groupEnd].depthBand,  refs[groupEnd].sortDepth,
                                  refs[groupEnd].renderLayer, refs[groupEnd].materialId, refs[groupEnd].effectiveBlend,
                                  refs[groupEnd].clipId};
      if (!key.SameBatch(nextKey)) {
        break;
      }
      ++groupEnd;
    }
    EmitBatchGroup(world, renderQueue, refs, groupBegin, groupEnd, key, vp, rendererIsGpu, vertWrite, batchCount);
    groupBegin = groupEnd;
  }

  world.RecordRenderTelemetry(static_cast<double>(SDL_GetTicksNS() - startNs) * 1e-3, batchCount);
}

}  // namespace octarine::particles
