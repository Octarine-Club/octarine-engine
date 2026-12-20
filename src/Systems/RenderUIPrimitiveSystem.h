#pragma once

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <memory>

#include "Components/CapsulePrimitiveComponent.h"
#include "Components/CirclePrimitiveComponent.h"
#include "Components/LinePrimitiveComponent.h"
#include "Components/SquarePrimitiveComponent.h"
#include "Components/TrianglePrimitiveComponent.h"
#include "Components/UIButtonComponent.h"
#include "Components/UIClipComponent.h"
#include "Components/UIFlexComponent.h"
#include "Components/UIFocusComponent.h"
#include "Components/UIRectComponent.h"
#include "ECS/Query.h"
#include "ECS/Registry.h"
#include "General/BlendMode.h"
#include "Renderer/RenderQueue.h"
#include "Systems/UILayoutMetrics.h"

namespace octarine::ui {

struct ResolvedCircle {
  glm::vec2 center{};
  float radiusX{};
  float radiusY{};
};

struct ResolvedCapsule {
  glm::vec2 start{};
  glm::vec2 end{};
  float radius{};
};

struct ResolvedTriangle {
  glm::vec2 p1{};
  glm::vec2 p2{};
  glm::vec2 p3{};
};

struct ResolvedLine {
  glm::vec2 start{};
  glm::vec2 end{};
};

// When `explicitRadius <= 0`, the circle/ellipse fills the resolved UIRectComponent. `offset`
// shifts the center relative to `rect.Center()`.
[[nodiscard]] inline ResolvedCircle ResolveCircle(const UIRectComponent& rect, const glm::vec2 offset,
                                                  const float explicitRadius, const float uiScale = 1.0f) {
  const glm::vec2 center = rect.Center() + offset * uiScale;
  if (explicitRadius > 0.0f) {
    const float scaledR = explicitRadius * uiScale;
    return {center, scaledR, scaledR};
  }
  static constexpr float kHalf = 0.5f;
  return {center, std::max(0.0f, rect.Width() * kHalf), std::max(0.0f, rect.Height() * kHalf)};
}

// When `localStart` and `localEnd` are both zero, the capsule spans the major axis of `rect` as a
// pill whose cap radius defaults to half the minor dimension. Explicit endpoints are interpreted as
// offsets from `(rect.left, rect.top)`.
[[nodiscard]] inline ResolvedCapsule ResolveCapsule(const UIRectComponent& rect, const glm::vec2 localStart,
                                                    const glm::vec2 localEnd, const float explicitRadius,
                                                    const float uiScale = 1.0f) {
  static constexpr float kHalf = 0.5f;
  const float w = std::max(0.0f, rect.Width());
  const float h = std::max(0.0f, rect.Height());
  const float r = explicitRadius > 0.0f ? (explicitRadius * uiScale) : std::min(w, h) * kHalf;
  if (localStart != glm::vec2{0.0f, 0.0f} || localEnd != glm::vec2{0.0f, 0.0f}) {
    const glm::vec2 origin{rect.left, rect.top};
    return {origin + localStart * uiScale, origin + localEnd * uiScale, r};
  }
  const glm::vec2 center = rect.Center();
  if (w >= h) {
    return {{std::min(center.x, rect.left + r), center.y}, {std::max(center.x, rect.right - r), center.y}, r};
  }
  return {{center.x, std::min(center.y, rect.top + r)}, {center.x, std::max(center.y, rect.bottom - r)}, r};
}

// When all three vertices are zero, inscribes an upward-pointing isosceles triangle inside `rect`.
// Explicit vertices are offsets from `(rect.left, rect.top)`.
[[nodiscard]] inline ResolvedTriangle ResolveTriangle(const UIRectComponent& rect, const glm::vec2 localP1,
                                                      const glm::vec2 localP2, const glm::vec2 localP3,
                                                      const float uiScale = 1.0f) {
  if (localP1 != glm::vec2{0.0f, 0.0f} || localP2 != glm::vec2{0.0f, 0.0f} || localP3 != glm::vec2{0.0f, 0.0f}) {
    const glm::vec2 origin{rect.left, rect.top};
    return {origin + localP1 * uiScale, origin + localP2 * uiScale, origin + localP3 * uiScale};
  }
  static constexpr float kHalf = 0.5f;
  const float midX = (rect.left + rect.right) * kHalf;
  return {{midX, rect.top}, {rect.left, rect.bottom}, {rect.right, rect.bottom}};
}

// When both endpoints are zero, draws a centered segment along the major axis of `rect` (e.g. a
// horizontal or vertical UI divider). Explicit endpoints are offsets from `(rect.left, rect.top)`.
[[nodiscard]] inline ResolvedLine ResolveLine(const UIRectComponent& rect, const glm::vec2 localStart,
                                              const glm::vec2 localEnd, const float uiScale = 1.0f) {
  if (localStart != glm::vec2{0.0f, 0.0f} || localEnd != glm::vec2{0.0f, 0.0f}) {
    const glm::vec2 origin{rect.left, rect.top};
    return {origin + localStart * uiScale, origin + localEnd * uiScale};
  }
  const glm::vec2 center = rect.Center();
  if (rect.Width() >= rect.Height()) {
    return {{rect.left, center.y}, {rect.right, center.y}};
  }
  return {{center.x, rect.top}, {center.x, rect.bottom}};
}

[[nodiscard]] inline float SnapUiThickness(const float thickness, const float uiScale) noexcept {
  return thickness > 0.0f ? std::max(1.0f, std::round(thickness * uiScale)) : 0.0f;
}

}  // namespace octarine::ui

// Renders primitive components whose bounds are driven by UIRectComponent (layout-driven UI shapes).
// Registered after UILayoutSystem. World primitives without UIRectComponent continue through the
// parallel Render*PrimitiveSystem paths unchanged; the queries are disjoint because UI layout nodes
// carry no GlobalTransformComponent.
class RenderUIPrimitiveSystem {
 public:
  void operator()(const ContextFacade& ctx) {
    auto* registry = ctx.GetRegistry();
    EnsureQueries(registry);
    squareQuery_->Update();
    circleQuery_->Update();
    capsuleQuery_->Update();
    triangleQuery_->Update();
    lineQuery_->Update();

    const float uiScale = octarine::ui::ResolveUiScale(registry);
    auto& renderQueue = registry->Get<RenderQueue>();
    squareQuery_->ForEach(
        [&](const Entity entity, const UIRectComponent& rect, const SquarePrimitiveComponent& square) {
          const auto colors =
              octarine::ui::ResolveVisualState(registry, entity, square.color, square.borderColor, square.color);
          const float borderThickness =
              octarine::ui::SnapUiThickness(EffectiveBorderThickness(registry, entity, square, colors), uiScale);
          EmplaceSquare(renderQueue, rect, square, colors.bg, colors.border, borderThickness, uiScale);
        });
    circleQuery_->ForEach(
        [&](const Entity entity, const UIRectComponent& rect, const CirclePrimitiveComponent& circle) {
          EmplaceCircle(renderQueue, rect, circle, ResolveColor(registry, entity, circle.color), uiScale);
        });
    capsuleQuery_->ForEach(
        [&](const Entity entity, const UIRectComponent& rect, const CapsulePrimitiveComponent& capsule) {
          EmplaceCapsule(renderQueue, rect, capsule, ResolveColor(registry, entity, capsule.color), uiScale);
        });
    triangleQuery_->ForEach(
        [&](const Entity entity, const UIRectComponent& rect, const TrianglePrimitiveComponent& triangle) {
          EmplaceTriangle(renderQueue, rect, triangle, ResolveColor(registry, entity, triangle.color), uiScale);
        });
    lineQuery_->ForEach([&](const Entity entity, const UIRectComponent& rect, const LinePrimitiveComponent& line) {
      EmplaceLine(renderQueue, rect, line, ResolveColor(registry, entity, line.color), uiScale);
    });
    EmitDebugWireframes(registry, renderQueue, uiScale);
  }

 private:
  static octarine::Color ResolveColor(Registry* registry, const Entity entity, const octarine::Color& baseColor) {
    return octarine::ui::ResolveVisualState(registry, entity, baseColor, baseColor, baseColor).bg;
  }

  // Guarantees a visible 2px focus ring when :focus sets a border-color without specifying border-width,
  // while honoring explicit :focus { border-width: N; } or other pseudo-state border-width overrides.
  static float EffectiveBorderThickness(Registry* registry, const Entity entity, const SquarePrimitiveComponent& square,
                                        const octarine::ui::ResolvedVisualColors& resolved) {
    if (resolved.borderWidth >= 0.0f) {
      return resolved.borderWidth;
    }
    if (registry && resolved.border.a > 0 && registry->HasComponent<UIFocusComponent>(entity) &&
        registry->GetComponent<UIFocusComponent>(entity).isFocused &&
        registry->HasComponent<UIStyleStateComponent>(entity) &&
        registry->GetComponent<UIStyleStateComponent>(entity).focus.HasBorder()) {
      return std::max(square.borderThickness, 2.0f);
    }
    return square.borderThickness;
  }

  static void EmplaceSquare(RenderQueue& renderQueue, const UIRectComponent& rect,
                            const SquarePrimitiveComponent& square, const octarine::Color& activeColor,
                            const octarine::Color& activeBorderColor, const float borderThickness,
                            const float uiScale = 1.0f) {
    if (!rect.visible) return;
    const float ratio = std::clamp(square.fillRatio, 0.0f, 1.0f);
    if (ratio <= 0.0f && borderThickness <= 0.0f && square.trackColor.a == 0) return;

    EmplaceSquareTrack(renderQueue, rect, square, ratio, uiScale);
    EmplaceSquareFill(renderQueue, rect, square, activeColor, ratio, uiScale);
    EmplaceSquareBorder(renderQueue, rect, square, activeBorderColor, borderThickness, uiScale);
  }

  static void EmplaceSquareTrack(RenderQueue& renderQueue, const UIRectComponent& rect,
                                 const SquarePrimitiveComponent& square, const float ratio,
                                 const float uiScale = 1.0f) {
    if (ratio >= 1.0f || square.trackColor.a == 0) return;
    const float fullW = rect.Width();
    const float fullH = rect.Height();
    const auto layer = static_cast<unsigned int>(std::max(0, rect.layer));
    const float scaledCorner = square.cornerRadius * uiScale;
    const float r = std::min(scaledCorner, std::min(fullW, fullH) * 0.5f);
    const SDL_Color tcol{square.trackColor.r, square.trackColor.g, square.trackColor.b, square.trackColor.a};

    if (scaledCorner > 0.0f && r >= fullH * 0.45f) {
      const auto resolved = octarine::ui::ResolveCapsule(rect, {0.0f, 0.0f}, {0.0f, 0.0f}, r);
      auto& capCmd =
          renderQueue.EmplaceCapsule(layer, rect.top, nullptr, square.blendMode, rect.clipId, square.materialId);
      capCmd.start = {resolved.start.x, resolved.start.y};
      capCmd.end = {resolved.end.x, resolved.end.y};
      capCmd.radius = resolved.radius;
      capCmd.thickness = 1.0f;
      capCmd.color = tcol;
      capCmd.blendMode = octarine::ToSdlBlendMode(square.blendMode);
      capCmd.filled = true;
      return;
    }

    auto& cmd = renderQueue.EmplaceSquare(layer, rect.top, nullptr, square.blendMode, rect.clipId, square.materialId);
    cmd.destRect = {rect.left, rect.top, fullW, fullH};
    cmd.color = tcol;
    cmd.rotation = 0.0f;
    cmd.blendMode = octarine::ToSdlBlendMode(square.blendMode);
  }

  static void EmplaceSquareFill(RenderQueue& renderQueue, const UIRectComponent& rect,
                                const SquarePrimitiveComponent& square, const octarine::Color& activeColor,
                                const float ratio, const float uiScale = 1.0f) {
    if (ratio <= 0.0f || activeColor.a == 0) return;

    const float fullW = rect.Width();
    const float fullH = rect.Height();
    const float fillW = fullW * ratio;
    const auto layer = static_cast<unsigned int>(std::max(0, rect.layer));
    const float scaledCorner = square.cornerRadius * uiScale;
    const float r = std::min(scaledCorner, std::min(fullW, fullH) * 0.5f);
    const float depth = rect.top + (square.trackColor.a > 0 ? 0.005f : 0.0f);

    if (scaledCorner > 0.0f && r >= fullH * 0.45f) {
      UIRectComponent fillRect = rect;
      fillRect.right = rect.left + fillW;
      const auto resolved = octarine::ui::ResolveCapsule(fillRect, {0.0f, 0.0f}, {0.0f, 0.0f}, r);
      auto& capCmd =
          renderQueue.EmplaceCapsule(layer, depth, nullptr, square.blendMode, rect.clipId, square.materialId);
      capCmd.start = {resolved.start.x, resolved.start.y};
      capCmd.end = {resolved.end.x, resolved.end.y};
      capCmd.radius = resolved.radius;
      capCmd.thickness = 1.0f;
      capCmd.color = SDL_Color{activeColor.r, activeColor.g, activeColor.b, activeColor.a};
      capCmd.blendMode = octarine::ToSdlBlendMode(square.blendMode);
      capCmd.filled = true;
      return;
    }

    const float snappedFillW =
        (ratio >= 1.0f) ? fullW : ((fullW >= 1.0f) ? std::max(1.0f, std::floor(fillW + 0.5f)) : fillW);
    auto& cmd = renderQueue.EmplaceSquare(layer, depth, nullptr, square.blendMode, rect.clipId, square.materialId);
    cmd.destRect = {rect.left, rect.top, snappedFillW, fullH};
    cmd.color = SDL_Color{activeColor.r, activeColor.g, activeColor.b, activeColor.a};
    cmd.rotation = 0.0f;
    cmd.blendMode = octarine::ToSdlBlendMode(square.blendMode);
  }

  static void EmplaceSquareBorder(RenderQueue& renderQueue, const UIRectComponent& rect,
                                  const SquarePrimitiveComponent& square, const octarine::Color& borderColor,
                                  const float borderThickness = -1.0f, const float uiScale = 1.0f) {
    const float bt =
        (borderThickness >= 0.0f) ? borderThickness : octarine::ui::SnapUiThickness(square.borderThickness, uiScale);
    if (bt <= 0.0f || borderColor.a == 0) return;

    const float fullW = rect.Width();
    const float fullH = rect.Height();
    const auto layer = static_cast<unsigned int>(std::max(0, rect.layer));
    const SDL_Color bcol{borderColor.r, borderColor.g, borderColor.b, borderColor.a};
    const SDL_BlendMode bmode = octarine::ToSdlBlendMode(square.blendMode);
    const float scaledCorner = square.cornerRadius * uiScale;

    if (scaledCorner >= fullH * 0.45f && fullH > 0.0f) {
      const float r = std::min(scaledCorner, std::min(fullW, fullH) * 0.5f);
      const auto resolved = octarine::ui::ResolveCapsule(rect, {0.0f, 0.0f}, {0.0f, 0.0f}, r);
      auto& capCmd = renderQueue.EmplaceCapsule(layer, rect.top + 0.01f, nullptr, square.blendMode, rect.clipId,
                                                square.materialId);
      capCmd.start = {resolved.start.x, resolved.start.y};
      capCmd.end = {resolved.end.x, resolved.end.y};
      capCmd.radius = resolved.radius;
      capCmd.thickness = bt;
      capCmd.color = bcol;
      capCmd.blendMode = bmode;
      capCmd.filled = false;
      return;
    }

    // 4 crisp edge rectangles (top, bottom, left, right) drawn on top of the fill
    auto emitEdge = [&](const float x, const float y, const float w, const float h) {
      if (w <= 0.0f || h <= 0.0f) return;
      auto& ecmd =
          renderQueue.EmplaceSquare(layer, rect.top + 0.01f, nullptr, square.blendMode, rect.clipId, square.materialId);
      ecmd.destRect = {x, y, w, h};
      ecmd.color = bcol;
      ecmd.rotation = 0.0f;
      ecmd.blendMode = bmode;
    };
    const float sideH = std::max(0.0f, fullH - 2.0f * bt);
    emitEdge(rect.left, rect.top, fullW, bt);
    emitEdge(rect.left, rect.bottom - bt, fullW, bt);
    emitEdge(rect.left, rect.top + bt, bt, sideH);
    emitEdge(rect.right - bt, rect.top + bt, bt, sideH);
  }

  static void EmplaceCircle(RenderQueue& renderQueue, const UIRectComponent& rect,
                            const CirclePrimitiveComponent& circle, const octarine::Color& activeColor,
                            const float uiScale = 1.0f) {
    if (!rect.visible) return;
    const auto resolved = octarine::ui::ResolveCircle(rect, circle.position, circle.radius, uiScale);
    auto& cmd = renderQueue.EmplaceCircle(static_cast<unsigned int>(std::max(0, rect.layer)), rect.top, nullptr,
                                          circle.blendMode, rect.clipId, circle.materialId);
    cmd.center = {resolved.center.x, resolved.center.y};
    cmd.radiusX = resolved.radiusX;
    cmd.radiusY = resolved.radiusY;
    cmd.rotation = 0.0f;
    cmd.thickness = octarine::ui::SnapUiThickness(circle.thickness, uiScale);
    cmd.color = SDL_Color{activeColor.r, activeColor.g, activeColor.b, activeColor.a};
    cmd.blendMode = octarine::ToSdlBlendMode(circle.blendMode);
    cmd.filled = circle.filled;
  }

  static void EmplaceCapsule(RenderQueue& renderQueue, const UIRectComponent& rect,
                             const CapsulePrimitiveComponent& capsule, const octarine::Color& activeColor,
                             const float uiScale = 1.0f) {
    if (!rect.visible) return;
    const float ratio = std::clamp(capsule.fillRatio, 0.0f, 1.0f);
    if (ratio <= 0.0f) return;
    UIRectComponent effectiveRect = rect;
    if (ratio < 1.0f) {
      effectiveRect.right = rect.left + rect.Width() * ratio;
    }
    const auto resolved =
        octarine::ui::ResolveCapsule(effectiveRect, capsule.start, capsule.end, capsule.radius, uiScale);
    auto& cmd = renderQueue.EmplaceCapsule(static_cast<unsigned int>(std::max(0, rect.layer)), rect.top, nullptr,
                                           capsule.blendMode, rect.clipId, capsule.materialId);
    cmd.start = {resolved.start.x, resolved.start.y};
    cmd.end = {resolved.end.x, resolved.end.y};
    cmd.radius = resolved.radius;
    cmd.thickness = octarine::ui::SnapUiThickness(capsule.thickness, uiScale);
    cmd.color = SDL_Color{activeColor.r, activeColor.g, activeColor.b, activeColor.a};
    cmd.blendMode = octarine::ToSdlBlendMode(capsule.blendMode);
    cmd.filled = capsule.filled;
  }

  static void EmplaceTriangle(RenderQueue& renderQueue, const UIRectComponent& rect,
                              const TrianglePrimitiveComponent& triangle, const octarine::Color& activeColor,
                              const float uiScale = 1.0f) {
    if (!rect.visible) return;
    const auto resolved = octarine::ui::ResolveTriangle(rect, triangle.p1, triangle.p2, triangle.p3, uiScale);
    auto& cmd = renderQueue.EmplaceTriangle(static_cast<unsigned int>(std::max(0, rect.layer)), rect.top, nullptr,
                                            triangle.blendMode, rect.clipId, triangle.materialId);
    cmd.p1 = {resolved.p1.x, resolved.p1.y};
    cmd.p2 = {resolved.p2.x, resolved.p2.y};
    cmd.p3 = {resolved.p3.x, resolved.p3.y};
    cmd.thickness = octarine::ui::SnapUiThickness(triangle.thickness, uiScale);
    cmd.color = SDL_Color{activeColor.r, activeColor.g, activeColor.b, activeColor.a};
    cmd.blendMode = octarine::ToSdlBlendMode(triangle.blendMode);
    cmd.filled = triangle.filled;
  }

  static void EmplaceLine(RenderQueue& renderQueue, const UIRectComponent& rect, const LinePrimitiveComponent& line,
                          const octarine::Color& activeColor, const float uiScale = 1.0f) {
    if (!rect.visible) return;
    const auto resolved = octarine::ui::ResolveLine(rect, line.start, line.end, uiScale);
    auto& cmd = renderQueue.EmplaceLine(static_cast<unsigned int>(std::max(0, rect.layer)), rect.top, nullptr,
                                        line.blendMode, rect.clipId, line.materialId);
    cmd.start = {resolved.start.x, resolved.start.y};
    cmd.end = {resolved.end.x, resolved.end.y};
    cmd.thickness = octarine::ui::SnapUiThickness(line.thickness, uiScale);
    cmd.color = SDL_Color{activeColor.r, activeColor.g, activeColor.b, activeColor.a};
    cmd.blendMode = octarine::ToSdlBlendMode(line.blendMode);
  }

  static octarine::Color ResolveDebugWireframeColor(Registry* registry, const Entity entity, float& outThickness) {
    outThickness = 1.0f;
    if (registry->HasComponent<UIFocusComponent>(entity) &&
        registry->GetComponent<UIFocusComponent>(entity).isFocused) {
      outThickness = 2.0f;
      return {0xFF, 0xCC, 0x00, 0xFF};
    }
    if (registry->HasComponent<UIButtonComponent>(entity)) {
      return {0x44, 0xD0, 0x60, 0xDC};
    }
    if (registry->HasComponent<UIClipComponent>(entity)) {
      return {0xFF, 0x40, 0xFF, 0xDC};
    }
    if (registry->HasComponent<UIFlexComponent>(entity)) {
      return {0x00, 0xE5, 0xFF, 0xB4};
    }
    return {0x88, 0x70, 0xA0, 0xB4};
  }

  void EmitDebugWireframes(Registry* registry, RenderQueue& renderQueue, const float uiScale) {
    const auto* dbg = registry->TryGet<UIDebugConfig>();
    if (!dbg || !dbg->enabled) return;
    if (!rectQuery_) {
      rectQuery_ = registry->CreateQuery<UIRectComponent>();
    }
    rectQuery_->Update();
    static constexpr int kDebugLayerOffset = 1000;
    rectQuery_->ForEach([&](const Entity entity, const UIRectComponent& rect) {
      if (!rect.visible || rect.Width() <= 0.0f || rect.Height() <= 0.0f) return;
      float thickness = 1.0f;
      const octarine::Color color = ResolveDebugWireframeColor(registry, entity, thickness);
      UIRectComponent dbgRect = rect;
      dbgRect.layer = rect.layer + kDebugLayerOffset;
      SquarePrimitiveComponent sq;
      sq.borderThickness = thickness;
      EmplaceSquareBorder(renderQueue, dbgRect, sq, color, -1.0f, uiScale);
    });
  }

  void EnsureQueries(Registry* registry) {
    if (squareQuery_) return;
    squareQuery_ = registry->CreateQuery<UIRectComponent, SquarePrimitiveComponent>();
    circleQuery_ = registry->CreateQuery<UIRectComponent, CirclePrimitiveComponent>();
    capsuleQuery_ = registry->CreateQuery<UIRectComponent, CapsulePrimitiveComponent>();
    triangleQuery_ = registry->CreateQuery<UIRectComponent, TrianglePrimitiveComponent>();
    lineQuery_ = registry->CreateQuery<UIRectComponent, LinePrimitiveComponent>();
    rectQuery_ = registry->CreateQuery<UIRectComponent>();
  }

  std::unique_ptr<ComponentQuery<UIRectComponent, SquarePrimitiveComponent>> squareQuery_{};
  std::unique_ptr<ComponentQuery<UIRectComponent, CirclePrimitiveComponent>> circleQuery_{};
  std::unique_ptr<ComponentQuery<UIRectComponent, CapsulePrimitiveComponent>> capsuleQuery_{};
  std::unique_ptr<ComponentQuery<UIRectComponent, TrianglePrimitiveComponent>> triangleQuery_{};
  std::unique_ptr<ComponentQuery<UIRectComponent, LinePrimitiveComponent>> lineQuery_{};
  std::unique_ptr<ComponentQuery<UIRectComponent>> rectQuery_{};
};
