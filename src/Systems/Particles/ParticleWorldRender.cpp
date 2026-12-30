#include "Systems/Particles/ParticleWorldRender.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <numbers>

#include "Components/CameraComponents.h"
#include "ECS/Registry.h"
#include "Game/GameConfig.h"
#include "Renderer/RenderKey.h"
#include "Renderer/RenderQueue.h"

namespace octarine::particles {

namespace {

constexpr float kMinVisibleSizePx = 0.01F;
constexpr float kMinAlpha = 0.001F;
constexpr float kSqrtTwo = std::numbers::sqrt2_v<float>;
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

struct StagingWriteContext {
  SDL_Vertex* verts = nullptr;
  std::size_t maxVerts = 0U;
  std::size_t vertWrite = 0U;
  std::uint32_t batchCount = 0U;
  std::uint32_t droppedQuads = 0U;
  ParticleBatchEmitFn emitBatch = nullptr;
  void* emitUserData = nullptr;
};

[[nodiscard]] ParticleRenderViewport ResolveRenderViewport(const Registry& registry) noexcept {
  ParticleRenderViewport vp{};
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

[[nodiscard]] ParticleLayerYSort LookupLayerYSort(const ParticleRenderOptions& options,
                                                  const std::uint32_t layer) noexcept {
  if (options.layerYSortFn != nullptr) {
    return options.layerYSortFn(options.layerYSortUserData, layer);
  }
  return ParticleLayerYSort{};
}

[[nodiscard]] ParticleLayerYSort RenderQueueYSortLookup(const void* userData, const std::uint32_t layer) noexcept {
  const auto* rq = static_cast<const RenderQueue*>(userData);
  const RenderQueue::LayerYSortConfig cfg = rq->GetLayerYSort(layer);
  return ParticleLayerYSort{cfg.enabled, cfg.bandPx};
}

[[nodiscard]] SDL_Texture* ResolveBlockTexture(const ParticleWorld& world, const ParticleRenderOptions& options,
                                               const std::uint32_t textureSlot) noexcept {
  if (textureSlot == 0U) {
    return nullptr;
  }
  if (options.textureLookupFn != nullptr) {
    return options.textureLookupFn(options.textureLookupUserData, textureSlot);
  }
  const auto* texSlot = world.GetTextureSlot(textureSlot);
  return (texSlot != nullptr) ? texSlot->texture : nullptr;
}

[[nodiscard]] std::int64_t QuantizeYBand(const float depth, const ParticleLayerYSort& ySort) noexcept {
  if (!ySort.enabled || !std::isfinite(ySort.bandPx) || ySort.bandPx <= 0.0F || !std::isfinite(depth)) {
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

[[nodiscard]] UvRect SanitizeUvRect(const UvRect& uv) noexcept {
  if (!std::isfinite(uv.u0) || !std::isfinite(uv.v0) || !std::isfinite(uv.u1) || !std::isfinite(uv.v1)) {
    return kUnitUv;
  }
  return uv;
}

[[nodiscard]] UvRect ResolveParticleUv(const EmitterLayerDef& layer, const float t, const float invLife,
                                       const std::uint8_t startFrame, const bool hasTexture) noexcept {
  if (!hasTexture) {
    return kUnitUv;
  }
  const std::uint16_t frameCount =
      std::min<std::uint16_t>(layer.uvFrameCount, static_cast<std::uint16_t>(kMaxFlipbookFrames));
  if (frameCount <= 1U) {
    return (frameCount == 1U) ? SanitizeUvRect(layer.uvFrames[0]) : kUnitUv;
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
  return SanitizeUvRect(layer.uvFrames[idx]);
}

[[nodiscard]] float SanitizeUnitFloat(const float value) noexcept {
  if (!std::isfinite(value)) {
    return 0.0F;
  }
  return std::clamp(value, 0.0F, 1.0F);
}

[[nodiscard]] float SafeSpeed2D(const float vx, const float vy) noexcept {
  const float speedSq = (vx * vx) + (vy * vy);
  if (std::isfinite(speedSq)) {
    return std::sqrt(speedSq);
  }
  if (!std::isfinite(vx) || !std::isfinite(vy)) {
    return 0.0F;
  }
  const auto dvx = static_cast<double>(vx);
  const auto dvy = static_cast<double>(vy);
  return static_cast<float>(std::sqrt((dvx * dvx) + (dvy * dvy)));
}

[[nodiscard]] SDL_FColor ComputeParticleColor(const EmitterLayerDef& layer, const SDL_FColor blockTint, const float t,
                                              const float seed01, const float vx, const float vy,
                                              const float rfAlphaScale, const bool useShaderData) noexcept {
  const SDL_FColor lutCol = layer.colorLut.Sample(t);
  const float alpha = SanitizeUnitFloat(lutCol.a * blockTint.a * rfAlphaScale);
  if (useShaderData) {
    const float speed = SafeSpeed2D(vx, vy);
    const float speedRef = std::isfinite(layer.shaderSpeedRef) ? std::max(layer.shaderSpeedRef, 0.001F) : 0.001F;
    const float speedNorm = std::isfinite(speed) ? std::clamp(speed / speedRef, 0.0F, 1.0F) : 1.0F;
    return SDL_FColor{SanitizeUnitFloat(t), SanitizeUnitFloat(seed01), speedNorm, alpha};
  }
  return SDL_FColor{
      SanitizeUnitFloat(lutCol.r * blockTint.r),
      SanitizeUnitFloat(lutCol.g * blockTint.g),
      SanitizeUnitFloat(lutCol.b * blockTint.b),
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

void EmitStagedBatch(StagingWriteContext& out, const BatchGroupKey& key, const std::size_t startVert,
                     const std::size_t vertCount) noexcept {
  if (vertCount == 0U || (vertCount % 4U) != 0U) {
    return;
  }
  StagedParticleBatch batch{};
  batch.texture = key.texture;
  batch.depthBand = key.depthBand;
  batch.sortDepth = key.sortDepth;
  batch.renderLayer = key.renderLayer;
  batch.materialId = key.materialId;
  batch.blendMode = key.blendMode;
  batch.clipId = key.clipId;
  batch.firstVertex = startVert;
  batch.vertexCount = vertCount;
  // Always pass logical total index count ((vertexCount / 4) * 6); DrawParticleBatch chunks > 60k verts.
  batch.indexCount = (vertCount / 4U) * 6U;
  batch.indices = ParticleWorld::SharedQuadIndices().data();
  if (out.emitBatch != nullptr) {
    out.emitBatch(out.emitUserData, batch);
  }
  ++out.batchCount;
}

[[nodiscard]] bool SubmitSingleStagedBatch(const SDL_Vertex* vertices, const StagedParticleBatch& batch,
                                           RenderQueue& renderQueue) {
  constexpr auto kMaxInt = static_cast<std::size_t>(std::numeric_limits<int>::max());
  if (vertices == nullptr || batch.indices == nullptr || batch.vertexCount == 0U || (batch.vertexCount % 4U) != 0U ||
      batch.vertexCount > kMaxInt || batch.indexCount > kMaxInt || batch.indexCount != (batch.vertexCount / 4U) * 6U) {
    return false;
  }
  const auto layer = static_cast<unsigned int>(std::max(0, batch.renderLayer));
  ParticleBatchCommand& cmd = renderQueue.EmplaceParticleBatch(layer, batch.sortDepth, batch.texture, batch.blendMode,
                                                               batch.clipId, batch.materialId);
  cmd.vertices = vertices + batch.firstVertex;
  cmd.indices = batch.indices;
  cmd.texture = batch.texture;
  cmd.vertexCount = static_cast<int>(batch.vertexCount);
  cmd.indexCount = static_cast<int>(batch.indexCount);
  cmd.blendMode = octarine::ToSdlBlendMode(batch.blendMode);
  return true;
}

[[nodiscard]] bool CompareRenderBlockRefs(const ParticleWorld::RenderBlockRef& a,
                                          const ParticleWorld::RenderBlockRef& b) noexcept {
  if (a.renderLayer != b.renderLayer) return a.renderLayer < b.renderLayer;
  if (a.depthBand != b.depthBand) return a.depthBand < b.depthBand;
  if (a.isShadowOnly != b.isShadowOnly) return a.isShadowOnly;
  if (a.materialId != b.materialId) return a.materialId < b.materialId;
  if (a.effectiveBlend != b.effectiveBlend) return a.effectiveBlend < b.effectiveBlend;
  if (a.texture != b.texture) return std::less<const SDL_Texture*>{}(a.texture, b.texture);
  return a.clipId < b.clipId;
}

[[nodiscard]] ParticleWorld::RenderBlockRef BuildShadowBlockRef(const ParticleRenderOptions& options,
                                                                const ParticleWorld::BlockHeader& hdr,
                                                                const std::uint16_t blockIdx,
                                                                const std::int32_t shadowLayer) noexcept {
  const auto unsignedShadowLayer = static_cast<std::uint32_t>(shadowLayer);
  const ParticleLayerYSort shadowYSort = LookupLayerYSort(options, unsignedShadowLayer);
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

[[nodiscard]] bool TryBuildBlockRefs(const ParticleWorld& world, const ParticleRenderOptions& options,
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

  const auto unsignedLayer = static_cast<std::uint32_t>(std::max(0, hdr.renderLayer));
  const ParticleLayerYSort ySort = LookupLayerYSort(options, unsignedLayer);
  const float repY = ySort.enabled ? hdr.sortAnchorY : 0.0F;

  outBodyRef = ParticleWorld::RenderBlockRef{};
  outBodyRef.texture = ResolveBlockTexture(world, options, layer.textureSlot);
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
    outShadowRef = BuildShadowBlockRef(options, hdr, blockIdx, layer.shadowLayer);
    outBodyRef.suppressInlineShadow = true;
    hasSeparateShadowRef = true;
  }
  return true;
}

void BuildSortedBlockRefs(const ParticleWorld& world, const ParticleRenderOptions& options,
                          std::vector<ParticleWorld::RenderBlockRef>& refs) {
  refs.clear();
  const bool reducedFlash = world.ReducedFlash();

  for (const std::uint16_t blockIdx : world.ActiveBlocks()) {
    ParticleWorld::RenderBlockRef bodyRef{};
    ParticleWorld::RenderBlockRef shadowRef{};
    bool hasSeparateShadowRef = false;
    if (TryBuildBlockRefs(world, options, blockIdx, reducedFlash, bodyRef, shadowRef, hasSeparateShadowRef)) {
      if (hasSeparateShadowRef) {
        refs.push_back(shadowRef);
      }
      refs.push_back(bodyRef);
    }
  }
  std::ranges::sort(refs, CompareRenderBlockRefs);
}

struct BlockEmitContext {
  const EmitterLayerDef* layer = nullptr;
  const ParticleWorld::BlockHeader* hdr = nullptr;
  const ParticleBlock2D* blk = nullptr;
  const ParticleBlockHeight* hBlk = nullptr;
  ParticleVisibilityFn visFn = nullptr;
  void* visUserData = nullptr;
  std::int32_t visLayer = 0;
  float viewMinX = 0.0F;
  float viewMinY = 0.0F;
  float viewMaxX = 0.0F;
  float viewMaxY = 0.0F;
  float camX = 0.0F;
  float camY = 0.0F;
  float zoom = 1.0F;
  float rfAlphaScale = 1.0F;
  float rfSizeScale = 1.0F;
  bool useShaderData = false;
  bool hasTexture = false;
  bool drawShadow = false;
};

[[nodiscard]] bool AreQuadBoundsFinite(const float cx, const float cy, const float ax, const float ay, const float bx,
                                       const float by) noexcept {
  return std::isfinite(std::abs(cx) + std::abs(ax) + std::abs(bx)) &&
         std::isfinite(std::abs(cy) + std::abs(ay) + std::abs(by));
}

[[nodiscard]] bool ResolveBlockViewport(const bool isFixed, const ParticleRenderViewport& vp,
                                        BlockEmitContext& outCtx) noexcept {
  const float viewX = isFixed ? 0.0F : vp.camRect.x;
  const float viewY = isFixed ? 0.0F : vp.camRect.y;
  const float viewW = isFixed ? vp.winW : vp.camRect.w;
  const float viewH = isFixed ? vp.winH : vp.camRect.h;
  const float zoom = isFixed ? 1.0F : vp.zoom;
  if (!std::isfinite(viewX) || !std::isfinite(viewY) || !std::isfinite(viewW) || !std::isfinite(viewH) ||
      (!isFixed && (!std::isfinite(zoom) || zoom <= 0.0F))) {
    return false;
  }
  const float viewMaxX = viewX + viewW;
  const float viewMaxY = viewY + viewH;
  if (!std::isfinite(viewMaxX) || !std::isfinite(viewMaxY)) {
    return false;
  }
  outCtx.viewMinX = viewX;
  outCtx.viewMinY = viewY;
  outCtx.viewMaxX = viewMaxX;
  outCtx.viewMaxY = viewMaxY;
  outCtx.camX = viewX;
  outCtx.camY = viewY;
  outCtx.zoom = zoom;
  return true;
}

[[nodiscard]] bool IsOutsideFrustum(const float wx, const float wy, const float zOffset, const float halfExtent,
                                    const BlockEmitContext& ctx) noexcept {
  if (!std::isfinite(wx) || !std::isfinite(wy) || !std::isfinite(zOffset) || !std::isfinite(halfExtent)) {
    return true;
  }
  const float topY = wy - zOffset - halfExtent;
  const float botY = wy + halfExtent;
  return (wx + halfExtent) < ctx.viewMinX || (wx - halfExtent) > ctx.viewMaxX || botY < ctx.viewMinY ||
         topY > ctx.viewMaxY;
}

void ResolveStretchedDirectionAndSpeed(const float vx, const float vy, float& fx, float& fy, double& speed) noexcept {
  fx = 1.0F;
  fy = 0.0F;
  speed = 0.0;
  const float speedSqF = (vx * vx) + (vy * vy);
  if (std::isfinite(speedSqF)) {
    if (speedSqF > kMinSpeedSq) {
      const float speedF = std::sqrt(speedSqF);
      fx = vx / speedF;
      fy = vy / speedF;
      speed = static_cast<double>(speedF);
    }
    return;
  }
  if (!std::isfinite(vx) || !std::isfinite(vy)) {
    return;
  }
  const auto dvx = static_cast<double>(vx);
  const auto dvy = static_cast<double>(vy);
  speed = std::sqrt((dvx * dvx) + (dvy * dvy));
  fx = static_cast<float>(dvx / speed);
  fy = static_cast<float>(dvy / speed);
}

void ComputeQuadAxes(const EmitterLayerDef& layer, const float halfW, const float halfH, const float rot,
                     const float vx, const float vy, float& ax, float& ay, float& bx, float& by) noexcept {
  if (layer.renderMode == ParticleRenderMode::Stretched) {
    float fx = 1.0F;
    float fy = 0.0F;
    double speed = 0.0;
    ResolveStretchedDirectionAndSpeed(vx, vy, fx, fy, speed);
    const float safeMinStretch = std::isfinite(layer.minStretch) ? layer.minStretch : 1.0F;
    const float safeMaxStretch =
        std::isfinite(layer.maxStretch) ? std::max(safeMinStretch, layer.maxStretch) : safeMinStretch;
    const float safeScale = std::isfinite(layer.stretchScale) ? layer.stretchScale : 0.0F;
    const double rawStretch = static_cast<double>(safeMinStretch) + (speed * static_cast<double>(safeScale));
    const auto stretch = static_cast<float>(
        std::clamp(rawStretch, static_cast<double>(safeMinStretch), static_cast<double>(safeMaxStretch)));
    const float halfLen = halfW * stretch;
    ax = fx * halfLen;
    ay = fy * halfLen;
    bx = -fy * halfH;
    by = fx * halfH;
    return;
  }
  if (rot == 0.0F || !std::isfinite(rot)) {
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

void EmitShadowQuad(const EmitterLayerDef& layer, const float screenX, const float screenGroundY,
                    const float halfScreenW, const float z, const float bodyAlpha, StagingWriteContext& out) noexcept {
  const float heightFactor = 1.0F / (1.0F + (std::max(0.0F, z) * kShadowHeightFalloff));
  if (!std::isfinite(layer.shadowScale)) {
    return;
  }
  const float shW = halfScreenW * layer.shadowScale * heightFactor;
  const float shH = shW * kShadowAspect;
  if (!AreQuadBoundsFinite(screenX, screenGroundY, shW, 0.0F, 0.0F, shH)) {
    return;
  }
  if (out.maxVerts < 4U || out.vertWrite > out.maxVerts - 4U) {
    ++out.droppedQuads;
    return;
  }
  const SDL_FColor shCol{0.0F, 0.0F, 0.0F, SanitizeUnitFloat(layer.shadowAlpha * bodyAlpha * heightFactor)};
  WriteQuadVertices(out.verts + out.vertWrite, screenX, screenGroundY, shW, 0.0F, 0.0F, shH, shCol, kUnitUv);
  out.vertWrite += 4U;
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
  if (IsOutsideFrustum(wx, wy, outZOffset, cullExtent, ctx)) {
    return false;
  }
  if (ctx.visFn != nullptr && !ctx.visFn(ctx.visUserData, wx, wy, ctx.visLayer)) {
    return false;
  }
  return true;
}

void EmitSingleParticleShadow(const BlockEmitContext& ctx, const std::uint16_t i, StagingWriteContext& out) noexcept {
  float halfWorldW = 0.0F;
  float halfWorldH = 0.0F;
  float z = 0.0F;
  float zOffset = 0.0F;
  if (!PrepareVisibleParticle(ctx, i, halfWorldW, halfWorldH, z, zOffset)) {
    return;
  }
  const EmitterLayerDef& layer = *ctx.layer;
  const ParticleBlock2D& blk = *ctx.blk;
  const float bodyAlpha = SanitizeUnitFloat(layer.colorLut.Sample(blk.t[i]).a * ctx.hdr->tint.a * ctx.rfAlphaScale);
  if (bodyAlpha <= kMinAlpha) {
    return;
  }

  float screenX = (blk.x[i] - ctx.camX) * ctx.zoom;
  float screenGroundY = (blk.y[i] - ctx.camY) * ctx.zoom;
  if (layer.snapToPixel) {
    screenX = std::floor(screenX + 0.5F);
    screenGroundY = std::floor(screenGroundY + 0.5F);
  }
  EmitShadowQuad(layer, screenX, screenGroundY, halfWorldW * ctx.zoom, z, bodyAlpha, out);
}

void EmitHollowRingVertices(const float cx, const float cy, const float halfW, const float halfH, const float rot,
                            const bool snapToPixel, const SDL_FColor color, StagingWriteContext& out) noexcept {
  const float cr = (rot == 0.0F || !std::isfinite(rot)) ? 1.0F : std::cos(rot);
  const float sr = (rot == 0.0F || !std::isfinite(rot)) ? 0.0F : std::sin(rot);
  const float outerAx = cr * halfW;
  const float outerAy = sr * halfW;
  const float outerBx = -sr * halfH;
  const float outerBy = cr * halfH;
  if (!AreQuadBoundsFinite(cx, cy, outerAx, outerAy, outerBx, outerBy)) {
    return;
  }
  constexpr std::size_t kRingVerts = kRingSegments * 4U;
  if (out.maxVerts < kRingVerts || out.vertWrite > out.maxVerts - kRingVerts) {
    out.droppedQuads += static_cast<std::uint32_t>(kRingSegments);
    return;
  }

  const float innerW = std::max(0.0F, std::min(halfW * kRingInnerRatio, halfW - kRingMinRimPx));
  const float innerH = std::max(0.0F, std::min(halfH * kRingInnerRatio, halfH - kRingMinRimPx));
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
    SDL_Vertex* dst = out.verts + out.vertWrite;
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
    out.vertWrite += 4U;
  }
}

void EmitSingleParticleBody(const BlockEmitContext& ctx, const std::uint16_t i, StagingWriteContext& out) noexcept {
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

  float screenX = (blk.x[i] - ctx.camX) * ctx.zoom;
  float screenBodyY = ((blk.y[i] - zOffset) - ctx.camY) * ctx.zoom;
  if (layer.snapToPixel) {
    screenX = std::floor(screenX + 0.5F);
    screenBodyY = std::floor(screenBodyY + 0.5F);
  }

  if (layer.renderMode == ParticleRenderMode::Ring && layer.materialId == 0U && !ctx.hasTexture) {
    EmitHollowRingVertices(screenX, screenBodyY, halfWorldW * ctx.zoom, halfWorldH * ctx.zoom, blk.rot[i],
                           layer.snapToPixel, color, out);
    return;
  }

  float ax = 0.0F;
  float ay = 0.0F;
  float bx = 0.0F;
  float by = 0.0F;
  ComputeQuadAxes(layer, halfWorldW * ctx.zoom, halfWorldH * ctx.zoom, blk.rot[i], blk.vx[i], blk.vy[i], ax, ay, bx,
                  by);
  if (!AreQuadBoundsFinite(screenX, screenBodyY, ax, ay, bx, by)) {
    return;
  }

  if (out.maxVerts < 4U || out.vertWrite > out.maxVerts - 4U) {
    ++out.droppedQuads;
    return;
  }

  const UvRect uv = ResolveParticleUv(layer, t, blk.invLife[i], UnpackFlipbookStart(meta), ctx.hasTexture);
  WriteQuadVertices(out.verts + out.vertWrite, screenX, screenBodyY, ax, ay, bx, by, color, uv);
  out.vertWrite += 4U;
}

[[nodiscard]] bool BuildBlockEmitContext(const ParticleWorld& world, const ParticleWorld::RenderBlockRef& ref,
                                         const ParticleRenderViewport& vp, const bool rendererIsGpu,
                                         BlockEmitContext& outCtx) noexcept {
  const ParticleWorld::BlockHeader& hdr = world.Headers()[ref.blockIdx];
  const ParticleEffectDef* effect = world.Effects().GetEffect(hdr.effectId);
  if (effect == nullptr || hdr.layerIdx >= effect->layerCount) {
    return false;
  }
  const EmitterLayerDef& layer = effect->layers[hdr.layerIdx];
  const bool reducedFlash = world.ReducedFlash();

  outCtx = BlockEmitContext{};
  if (!ResolveBlockViewport(hdr.isFixed, vp, outCtx)) {
    return false;
  }
  outCtx.layer = &layer;
  outCtx.hdr = &hdr;
  outCtx.blk = &world.Blocks2D()[ref.blockIdx];
  outCtx.hBlk =
      (hdr.heightBlockIdx != ParticleWorld::kInvalidBlock) ? &world.BlocksHeight()[hdr.heightBlockIdx] : nullptr;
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

void EmitBlockToStaging(const ParticleWorld& world, const ParticleWorld::RenderBlockRef& ref,
                        const ParticleRenderViewport& vp, const bool rendererIsGpu, const bool shadowsOnly,
                        StagingWriteContext& out) noexcept {
  BlockEmitContext ctx{};
  if (!BuildBlockEmitContext(world, ref, vp, rendererIsGpu, ctx)) {
    return;
  }
  if (shadowsOnly && !ctx.drawShadow) {
    return;
  }
  const std::uint16_t count =
      std::min<std::uint16_t>(ctx.hdr->count, static_cast<std::uint16_t>(ParticleWorld::kBlockSize));
  if (shadowsOnly) {
    for (std::uint16_t i = 0U; i < count; ++i) {
      EmitSingleParticleShadow(ctx, i, out);
    }
    return;
  }
  for (std::uint16_t i = 0U; i < count; ++i) {
    EmitSingleParticleBody(ctx, i, out);
  }
}

void EmitBatchGroup(const ParticleWorld& world, const std::vector<ParticleWorld::RenderBlockRef>& refs,
                    const std::size_t groupBegin, const std::size_t groupEnd, const BatchGroupKey& key,
                    const ParticleRenderViewport& vp, const bool rendererIsGpu, StagingWriteContext& out) noexcept {
  std::size_t batchStartVert = out.vertWrite;
  for (std::size_t i = groupBegin; i < groupEnd; ++i) {
    if (refs[i].isShadowOnly || !refs[i].suppressInlineShadow) {
      EmitBlockToStaging(world, refs[i], vp, rendererIsGpu, true, out);
    }
  }

  // Shadows must render untextured with standard alpha blending and default shader; flush them
  // separately whenever the body batch uses a texture, custom shader, or non-Blend mode.
  const bool needsSeparateShadowPass =
      (key.texture != nullptr) || (key.materialId != 0U) || (key.blendMode != BlendMode::Blend);
  if (needsSeparateShadowPass && out.vertWrite > batchStartVert) {
    const BatchGroupKey shadowKey{nullptr, key.depthBand,    key.sortDepth, key.renderLayer,
                                  0U,      BlendMode::Blend, key.clipId};
    EmitStagedBatch(out, shadowKey, batchStartVert, out.vertWrite - batchStartVert);
    batchStartVert = out.vertWrite;
  }

  for (std::size_t i = groupBegin; i < groupEnd; ++i) {
    if (!refs[i].isShadowOnly) {
      EmitBlockToStaging(world, refs[i], vp, rendererIsGpu, false, out);
    }
  }
  EmitStagedBatch(out, key, batchStartVert, out.vertWrite - batchStartVert);
}

void AppendBatchToVector(void* userData, const StagedParticleBatch& batch) {
  auto* batches = static_cast<std::vector<StagedParticleBatch>*>(userData);
  batches->push_back(batch);
}

struct RenderQueueSubmitContext {
  const SDL_Vertex* vertices = nullptr;
  RenderQueue* renderQueue = nullptr;
};

void EmitBatchToRenderQueue(void* userData, const StagedParticleBatch& batch) {
  auto* ctx = static_cast<RenderQueueSubmitContext*>(userData);
  static_cast<void>(SubmitSingleStagedBatch(ctx->vertices, batch, *ctx->renderQueue));
}

}  // namespace

ParticleStagingStats BuildParticleVertices(const ParticleWorld& world, const ParticleRenderOptions& options,
                                           SDL_Vertex* vertexBuf, const std::size_t maxVertices,
                                           std::vector<ParticleWorld::RenderBlockRef>& blockRefsScratch,
                                           const ParticleBatchEmitFn emitBatch, void* emitUserData) {
  ParticleStagingStats stats{};
  if (world.ActiveBlockCount() == 0U) {
    return stats;
  }

  BuildSortedBlockRefs(world, options, blockRefsScratch);
  if (blockRefsScratch.empty()) {
    return stats;
  }

  StagingWriteContext out{};
  out.verts = vertexBuf;
  out.maxVerts = (vertexBuf != nullptr) ? maxVertices : 0U;
  out.emitBatch = emitBatch;
  out.emitUserData = emitUserData;

  std::size_t groupBegin = 0U;
  while (groupBegin < blockRefsScratch.size()) {
    const BatchGroupKey key{blockRefsScratch[groupBegin].texture,    blockRefsScratch[groupBegin].depthBand,
                            blockRefsScratch[groupBegin].sortDepth,  blockRefsScratch[groupBegin].renderLayer,
                            blockRefsScratch[groupBegin].materialId, blockRefsScratch[groupBegin].effectiveBlend,
                            blockRefsScratch[groupBegin].clipId};
    std::size_t groupEnd = groupBegin + 1U;
    while (groupEnd < blockRefsScratch.size()) {
      const BatchGroupKey nextKey{blockRefsScratch[groupEnd].texture,    blockRefsScratch[groupEnd].depthBand,
                                  blockRefsScratch[groupEnd].sortDepth,  blockRefsScratch[groupEnd].renderLayer,
                                  blockRefsScratch[groupEnd].materialId, blockRefsScratch[groupEnd].effectiveBlend,
                                  blockRefsScratch[groupEnd].clipId};
      if (!key.SameBatch(nextKey)) {
        break;
      }
      ++groupEnd;
    }
    EmitBatchGroup(world, blockRefsScratch, groupBegin, groupEnd, key, options.viewport, options.rendererIsGpu, out);
    groupBegin = groupEnd;
  }

  stats.vertexCount = out.vertWrite;
  stats.batchCount = out.batchCount;
  stats.droppedQuads = out.droppedQuads;
  return stats;
}

void BuildParticleRenderStaging(const ParticleWorld& world, const ParticleRenderOptions& options,
                                ParticleRenderStaging& staging) {
  if (staging.vertices.empty()) {
    staging.vertices.resize(static_cast<std::size_t>(world.MaxVertexQuads()) * 4U);
  }
  staging.ClearFrame();
  staging.batches.reserve(world.ActiveBlockCount());
  const ParticleStagingStats stats =
      BuildParticleVertices(world, options, staging.vertices.data(), staging.vertices.size(), staging.blockRefs,
                            &AppendBatchToVector, &staging.batches);
  staging.vertexCount = stats.vertexCount;
  staging.droppedQuads = stats.droppedQuads;
}

std::uint32_t SubmitStagedParticleBatches(const ParticleRenderStaging& staging, RenderQueue& renderQueue) {
  std::uint32_t submitted = 0U;
  const SDL_Vertex* vertices = staging.vertices.data();
  const std::size_t maxVerts = staging.vertices.size();
  for (const StagedParticleBatch& batch : staging.batches) {
    if (batch.firstVertex > maxVerts || batch.vertexCount > maxVerts - batch.firstVertex) {
      continue;
    }
    if (SubmitSingleStagedBatch(vertices, batch, renderQueue)) {
      ++submitted;
    }
  }
  return submitted;
}

void RenderParticleWorld(ParticleWorld& world, Registry& registry, RenderQueue& renderQueue, const bool rendererIsGpu) {
  const Uint64 startNs = SDL_GetTicksNS();

  if (world.ActiveBlockCount() == 0U) {
    world.RecordRenderTelemetry(static_cast<double>(SDL_GetTicksNS() - startNs) * 1e-3, 0U);
    return;
  }

  world.EnsureVertexScratchCapacity(world.EstimateRequiredVertexQuads());

  ParticleRenderOptions options{};
  options.viewport = ResolveRenderViewport(registry);
  options.layerYSortFn = &RenderQueueYSortLookup;
  options.layerYSortUserData = &renderQueue;
  options.rendererIsGpu = rendererIsGpu;

  RenderQueueSubmitContext submitCtx{world.VertexScratch().data(), &renderQueue};
  const ParticleStagingStats stats =
      BuildParticleVertices(world, options, world.VertexScratch().data(), world.VertexScratch().size(),
                            world.RenderBlockRefs(), &EmitBatchToRenderQueue, &submitCtx);
  if (stats.droppedQuads > 0U) {
    world.IncrementDroppedQuads(stats.droppedQuads);
  }
  world.RecordRenderTelemetry(static_cast<double>(SDL_GetTicksNS() - startNs) * 1e-3, stats.batchCount);
}

}  // namespace octarine::particles
