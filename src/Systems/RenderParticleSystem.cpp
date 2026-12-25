#include "Systems/RenderParticleSystem.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "Components/CameraComponents.h"
#include "Game/GameConfig.h"
#include "General/BlendMode.h"
#include "Renderer/RenderCommands.h"
#include "Renderer/RenderQueue.h"
#include "Systems/ParticleSimulationSystem.h"

namespace {

constexpr float kMinVisibleSizePx = 0.01f;

struct RenderViewport {
  octarine::Rect camRect{0.0f, 0.0f, 1280.0f, 720.0f};
  float zoom = 1.0f;
  float winW = 1280.0f;
  float winH = 720.0f;
};

[[nodiscard]] std::uint8_t LerpChannel(const std::uint8_t startVal, const std::uint8_t endVal, const float t) noexcept {
  const auto a = static_cast<float>(startVal);
  const auto b = static_cast<float>(endVal);
  const float v = std::clamp(a + ((b - a) * t), 0.0f, 255.0f);
  return static_cast<std::uint8_t>(std::lround(v));
}

[[nodiscard]] bool IsOutsideViewport(const float px, const float py, const float halfSize, const float viewX,
                                     const float viewY, const float viewW, const float viewH) noexcept {
  return (px + halfSize) < viewX || (px - halfSize) > (viewX + viewW) || (py + halfSize) < viewY ||
         (py - halfSize) > (viewY + viewH);
}

[[nodiscard]] RenderViewport ResolveRenderViewport(const Registry& registry) noexcept {
  RenderViewport vp{};
  if (const auto* camera = registry.TryGet<CameraComponent>()) {
    vp.camRect = camera->viewport;
    vp.zoom = camera->zoom > 0.001f ? camera->zoom : 1.0f;
  }
  vp.winW = vp.camRect.w;
  vp.winH = vp.camRect.h;
  if (const auto* cfg = registry.TryGet<GameConfig>()) {
    vp.winW = static_cast<float>(cfg->windowWidth);
    vp.winH = static_cast<float>(cfg->windowHeight);
  }
  return vp;
}

void EmitParticle(RenderQueue& renderQueue, const ParticlePool& pool, const std::uint32_t i, const RenderViewport& vp) {
  const float life = pool.Lifetime()[i];
  const float t = std::clamp(pool.Age()[i] * (life > 0.0f ? (1.0f / life) : 1.0f), 0.0f, 1.0f);

  const float startSize = pool.StartSize()[i];
  const float size = startSize + ((pool.EndSize()[i] - startSize) * t);
  if (size <= kMinVisibleSizePx) {
    return;
  }

  const std::uint8_t alpha = LerpChannel(pool.StartAlpha()[i], pool.EndAlpha()[i], t);
  if (alpha == 0u) {
    return;
  }

  const bool fixed = (pool.IsFixed()[i] != 0u);
  const float px = pool.X()[i];
  const float py = pool.Y()[i];
  const float rotation = pool.Rotation()[i];
  const float halfSize = size * 0.5f;
  // Rotated squares have a bounding half-extent up to halfSize * sqrt(2).
  constexpr float kSqrtTwo = 1.4142136f;
  const float cullHalfSize = (rotation != 0.0f) ? (halfSize * kSqrtTwo) : halfSize;
  const float viewX = fixed ? 0.0f : vp.camRect.x;
  const float viewY = fixed ? 0.0f : vp.camRect.y;
  const float viewW = fixed ? vp.winW : vp.camRect.w;
  const float viewH = fixed ? vp.winH : vp.camRect.h;
  if (IsOutsideViewport(px, py, cullHalfSize, viewX, viewY, viewW, viewH)) {
    return;
  }

  const float screenSize = fixed ? size : (size * vp.zoom);
  const float halfScreen = screenSize * 0.5f;
  const float screenX = (fixed ? px : ((px - vp.camRect.x) * vp.zoom)) - halfScreen;
  const float screenY = (fixed ? py : ((py - vp.camRect.y) * vp.zoom)) - halfScreen;
  const SDL_Color color{LerpChannel(pool.StartR()[i], pool.EndR()[i], t),
                        LerpChannel(pool.StartG()[i], pool.EndG()[i], t),
                        LerpChannel(pool.StartB()[i], pool.EndB()[i], t), alpha};
  const auto layer = static_cast<unsigned int>(std::max(0, pool.Layer()[i]));
  const auto blend = static_cast<octarine::BlendMode>(pool.BlendMode()[i]);
  const std::uint8_t matId = pool.MaterialId()[i];
  const std::uint32_t texId = pool.TextureId()[i];
  const ParticlePool::TextureSlot* texSlot = (texId != 0u) ? pool.GetTextureSlot(texId) : nullptr;

  if (texSlot != nullptr && texSlot->texture != nullptr) {
    auto& cmd = renderQueue.EmplaceSprite(layer, py, texSlot->texture, blend, /*clipId=*/0, matId);
    cmd.destX = screenX;
    cmd.destY = screenY;
    cmd.destW = screenSize;
    cmd.destH = screenSize;
    cmd.srcRect = texSlot->srcRect;
    cmd.rotation = rotation;
    cmd.pivot = SDL_FPoint{halfScreen, halfScreen};
    cmd.flip = SDL_FLIP_NONE;
    cmd.texture = texSlot->texture;
    cmd.colorMod = color;
    cmd.blendMode = octarine::ToSdlBlendMode(blend);
    return;
  }

  auto& cmd = renderQueue.EmplaceSquare(layer, py, nullptr, blend, /*clipId=*/0, matId);
  cmd.destRect = SDL_FRect{screenX, screenY, screenSize, screenSize};
  cmd.color = color;
  cmd.rotation = rotation;
  cmd.pivot = SDL_FPoint{halfScreen, halfScreen};
  cmd.blendMode = octarine::ToSdlBlendMode(blend);
}

}  // namespace

void RenderParticleSystem::operator()(const ContextFacade& context) const {
  Registry* registry = context.GetRegistry();
  if (registry == nullptr) {
    return;
  }
  const auto* pool = registry->TryGet<ParticlePool>();
  auto* renderQueue = registry->TryGet<RenderQueue>();
  if (pool == nullptr || renderQueue == nullptr) {
    return;
  }

  const std::uint32_t count = pool->ActiveCount();
  if (count == 0u) {
    return;
  }

  const RenderViewport vp = ResolveRenderViewport(*registry);
  for (std::uint32_t i = 0; i < count; ++i) {
    EmitParticle(*renderQueue, *pool, i, vp);
  }
}
