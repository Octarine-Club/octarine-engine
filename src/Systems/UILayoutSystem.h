#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Components/UIOverlayPortalComponent.h"
#include "Systems/UILayoutMetrics.h"

class UILayoutSystem {
 public:
  void operator()(const ContextFacade& ctx) {
    auto* registry = ctx.GetRegistry();
    EnsureInitialized(registry);
    canvasQuery_->Update();

    const auto& gameConfig = registry->Get<GameConfig>();
    ui_scale_ = octarine::ui::ResolveUiScale(gameConfig);
    static constexpr std::size_t kMaxResolvedCacheEntries = 4096;
    if (resolved_frame_.size() > kMaxResolvedCacheEntries) {
      resolved_frame_.clear();
    }
    ++frame_gen_;

    canvases_scratch_.clear();
    canvasQuery_->ForEach([&](const Entity canvasEntity, const UICanvasComponent& canvas) {
      const float cw = (canvas.width > 0.f) ? (canvas.width * ui_scale_) : static_cast<float>(gameConfig.windowWidth);
      const float ch =
          (canvas.height > 0.f) ? (canvas.height * ui_scale_) : static_cast<float>(gameConfig.windowHeight);
      UIRectComponent canvasRect{0.f, 0.f, cw, ch, canvas.baseLayer};
      canvasRect.visible = IsEntityVisible(registry, canvasEntity);
      canvases_scratch_.emplace_back(canvasEntity, SnapRect(canvasRect));
    });

    for (const auto& [canvasEntity, canvasRect] : canvases_scratch_) {
      WriteRect(registry, canvasEntity, canvasRect);
      if (canvasRect.visible) {
        ResolveChildren(registry, canvasEntity, canvasRect);
      }
    }

    ResolveOverlayPortals(registry, gameConfig);
  }

 private:
  using CanvasQuery = ComponentQuery<UICanvasComponent>;
  using PortalQuery = ComponentQuery<UIOverlayPortalComponent>;

  void EnsureInitialized(Registry* registry) {
    if (!canvasQuery_) {
      canvasQuery_ = registry->CreateQuery<UICanvasComponent>();
    }
    if (!portalQuery_) {
      portalQuery_ = registry->CreateQuery<UIOverlayPortalComponent>();
    }
  }

  static UILayoutBoxComponent ScaledBox(UILayoutBoxComponent box, const float uiScale) {
    if (uiScale == 1.0f) return box;
    if (box.widthUnit == UIUnit::Px) box.width *= uiScale;
    if (box.heightUnit == UIUnit::Px) box.height *= uiScale;
    if (box.minWidthUnit == UIUnit::Px) box.minWidth *= uiScale;
    if (box.minHeightUnit == UIUnit::Px) box.minHeight *= uiScale;
    if (box.maxWidthUnit == UIUnit::Px) box.maxWidth *= uiScale;
    if (box.maxHeightUnit == UIUnit::Px) box.maxHeight *= uiScale;
    box.marginLeft *= uiScale;
    box.marginTop *= uiScale;
    box.marginRight *= uiScale;
    box.marginBottom *= uiScale;
    return box;
  }

  static UIFlexComponent ScaledFlex(UIFlexComponent flex, const float uiScale) {
    if (uiScale == 1.0f) return flex;
    flex.gap *= uiScale;
    if (flex.crossGap >= 0.0f) flex.crossGap *= uiScale;
    flex.paddingLeft *= uiScale;
    flex.paddingTop *= uiScale;
    flex.paddingRight *= uiScale;
    flex.paddingBottom *= uiScale;
    return flex;
  }

  static UIAnchorComponent ScaledAnchor(UIAnchorComponent anchor, const float uiScale) {
    if (uiScale == 1.0f) return anchor;
    anchor.offsetLeft *= uiScale;
    anchor.offsetTop *= uiScale;
    anchor.offsetRight *= uiScale;
    anchor.offsetBottom *= uiScale;
    return anchor;
  }

  static bool IsUILayoutParticipant(Registry* registry, const Entity entity) {
    return registry->HasComponent<UILayoutBoxComponent>(entity) || registry->HasComponent<UIAnchorComponent>(entity) ||
           registry->HasComponent<UIFlexComponent>(entity) || registry->HasComponent<TextLabelComponent>(entity) ||
           registry->HasComponent<SquarePrimitiveComponent>(entity) ||
           registry->HasComponent<SpriteComponent>(entity) || registry->HasComponent<UIButtonComponent>(entity) ||
           registry->HasComponent<UICanvasComponent>(entity) ||
           registry->HasComponent<UIOverlayPortalComponent>(entity);
  }

  static bool IsOverlayPortal(Registry* registry, const Entity entity) {
    return registry->HasComponent<UIOverlayPortalComponent>(entity);
  }

  static bool IsEntityVisible(Registry* registry, const Entity entity) {
    if (!IsUILayoutParticipant(registry, entity)) {
      return false;
    }
    if (registry->HasComponent<UILayoutBoxComponent>(entity)) {
      return registry->GetComponent<UILayoutBoxComponent>(entity).visible;
    }
    return true;
  }

  static UIRectComponent SnapRect(UIRectComponent rect) {
    if (!rect.visible) return rect;
    rect.left = std::floor(rect.left + 0.5f);
    rect.top = std::floor(rect.top + 0.5f);
    rect.right = std::floor(rect.right + 0.5f);
    rect.bottom = std::floor(rect.bottom + 0.5f);
    return rect;
  }

  [[nodiscard]] bool IsResolvedThisFrame(const Entity entity) const {
    const auto it = resolved_frame_.find(entity.id);
    return it != resolved_frame_.end() && it->second == frame_gen_;
  }

  void WriteRect(Registry* registry, const Entity entity, const UIRectComponent& rect) const {
    const UIRectComponent snapped = SnapRect(rect);
    if (snapped.visible) {
      resolved_frame_[entity.id] = frame_gen_;
    }
    if (registry->HasComponent<UIRectComponent>(entity)) {
      auto& dst = registry->GetComponent<UIRectComponent>(entity);
      const bool keepBlocksPointer = dst.blocksPointer;
      dst = snapped;
      dst.blocksPointer = keepBlocksPointer;
    } else {
      registry->AddComponent(entity, snapped);
    }
  }

  void MarkSubtreeHidden(Registry* registry, const Entity root) const {
    if (!IsUILayoutParticipant(registry, root)) return;
    hidden_stack_scratch_.clear();
    hidden_stack_scratch_.push_back(root);
    while (!hidden_stack_scratch_.empty()) {
      const Entity current = hidden_stack_scratch_.back();
      hidden_stack_scratch_.pop_back();
      if (!IsUILayoutParticipant(registry, current)) continue;
      UIRectComponent hiddenRect{};
      hiddenRect.visible = false;
      WriteRect(registry, current, hiddenRect);
      registry->ForEachChild(current, [&](const Entity child) { hidden_stack_scratch_.push_back(child); });
    }
  }

  static float ApplyMinMax(const float val, const float minVal, const UIUnit minUnit, const float maxVal,
                           const UIUnit maxUnit, const float avail) {
    static constexpr float kPercentScale = 0.01f;
    float out = val;
    if (minUnit == UIUnit::Px && minVal > 0.0f) out = std::max(out, minVal);
    if (minUnit == UIUnit::Percent && minVal > 0.0f) out = std::max(out, avail * minVal * kPercentScale);
    if (maxUnit == UIUnit::Px && maxVal > 0.0f) out = std::min(out, maxVal);
    if (maxUnit == UIUnit::Percent && maxVal > 0.0f) out = std::min(out, avail * maxVal * kPercentScale);
    return out;
  }

  float ClampBoxAxis(Registry* registry, const Entity entity, const bool isHorizontal, const float size,
                     const float avail) const {
    if (!registry->HasComponent<UILayoutBoxComponent>(entity)) return size;
    const auto box = ScaledBox(registry->GetComponent<UILayoutBoxComponent>(entity), ui_scale_);
    return isHorizontal ? ApplyMinMax(size, box.minWidth, box.minWidthUnit, box.maxWidth, box.maxWidthUnit, avail)
                        : ApplyMinMax(size, box.minHeight, box.minHeightUnit, box.maxHeight, box.maxHeightUnit, avail);
  }

  float MarginMain(Registry* registry, const Entity entity, const bool isRow) const {
    if (!registry->HasComponent<UILayoutBoxComponent>(entity)) return 0.0f;
    const auto b = ScaledBox(registry->GetComponent<UILayoutBoxComponent>(entity), ui_scale_);
    return isRow ? (b.marginLeft + b.marginRight) : (b.marginTop + b.marginBottom);
  }

  float MarginCross(Registry* registry, const Entity entity, const bool isRow) const {
    if (!registry->HasComponent<UILayoutBoxComponent>(entity)) return 0.0f;
    const auto b = ScaledBox(registry->GetComponent<UILayoutBoxComponent>(entity), ui_scale_);
    return isRow ? (b.marginTop + b.marginBottom) : (b.marginLeft + b.marginRight);
  }

  float ExplicitBoxWidthPx(Registry* registry, const Entity entity) const {
    if (!registry->HasComponent<UILayoutBoxComponent>(entity)) return 0.0f;
    const auto box = ScaledBox(registry->GetComponent<UILayoutBoxComponent>(entity), ui_scale_);
    if (box.widthUnit == UIUnit::Px && box.width > 0.0f) {
      return ClampBoxAxis(registry, entity, true, box.width, box.width);
    }
    if (box.maxWidthUnit == UIUnit::Px && box.maxWidth > 0.0f) {
      return box.maxWidth;
    }
    return 0.0f;
  }

  float KnownElementWidthPx(Registry* registry, const Entity entity) const {
    if (IsResolvedThisFrame(entity) && registry->HasComponent<UIRectComponent>(entity)) {
      const float rw = registry->GetComponent<UIRectComponent>(entity).Width();
      if (rw > 0.0f) return rw;
    }
    return ExplicitBoxWidthPx(registry, entity);
  }

  int ResolveLabelWrapWidth(Registry* registry, const Entity entity, const TextLabelComponent& lbl) const {
    if (lbl.wrapWidth > 0) {
      return std::max(1, static_cast<int>(std::lround(static_cast<float>(lbl.wrapWidth) * ui_scale_)));
    }
    if (!lbl.wrapToRect) return 0;

    // Do not read UIRectComponent on `entity` itself: it may hold last frame's pre-resize width.
    const float ownW = ExplicitBoxWidthPx(registry, entity);
    if (ownW > 0.0f) return static_cast<int>(ownW);

    float horizInset = MarginMain(registry, entity, true);
    std::optional<Entity> cur = registry->GetParent(entity);
    while (cur.has_value() && registry->IsAlive(*cur)) {
      if (registry->HasComponent<UIFlexComponent>(*cur)) {
        const auto fl = ScaledFlex(registry->GetComponent<UIFlexComponent>(*cur), ui_scale_);
        horizInset += fl.paddingLeft + fl.paddingRight;
      }
      const float ancW = KnownElementWidthPx(registry, *cur);
      if (ancW > 0.0f) return std::max(1, static_cast<int>(ancW - horizInset));
      horizInset += MarginMain(registry, *cur, true);
      cur = registry->GetParent(*cur);
    }
    return 0;
  }

  float MeasureLeafIntrinsicAxis(Registry* registry, const Entity entity, const bool isHorizontal) const {
    if (registry->HasComponent<TextLabelComponent>(entity)) {
      const auto& lbl = registry->GetComponent<TextLabelComponent>(entity);
      const int wrapW = ResolveLabelWrapWidth(registry, entity, lbl);
      const glm::vec2 textSz = octarine::ui::MeasureTextLabel(registry, lbl, wrapW, ui_scale_);
      return isHorizontal ? textSz.x : textSz.y;
    }
    if (registry->HasComponent<SpriteComponent>(entity)) {
      const auto& sp = registry->GetComponent<SpriteComponent>(entity);
      const float dim = isHorizontal ? sp.width : sp.height;
      if (dim > 0.0f) return dim * ui_scale_;
    }
    if (registry->HasComponent<SquarePrimitiveComponent>(entity)) {
      const auto& sq = registry->GetComponent<SquarePrimitiveComponent>(entity);
      const float dim = isHorizontal ? sq.width : sq.height;
      if (dim > 0.0f) return dim * ui_scale_;
    }
    return 0.0f;
  }

  float ResolveWrapContainerMain(Registry* registry, const Entity entity, const UIFlexComponent& flex,
                                 const bool isRow) const {
    const float pad = isRow ? (flex.paddingLeft + flex.paddingRight) : (flex.paddingTop + flex.paddingBottom);
    if (IsResolvedThisFrame(entity) && registry->HasComponent<UIRectComponent>(entity)) {
      const float rSpan = isRow ? registry->GetComponent<UIRectComponent>(entity).Width()
                                : registry->GetComponent<UIRectComponent>(entity).Height();
      if (rSpan > pad) return rSpan - pad;
    }
    if (registry->HasComponent<UILayoutBoxComponent>(entity)) {
      const auto box = ScaledBox(registry->GetComponent<UILayoutBoxComponent>(entity), ui_scale_);
      const UIUnit unit = isRow ? box.widthUnit : box.heightUnit;
      const float val = isRow ? box.width : box.height;
      if (unit == UIUnit::Px && val > pad) return val - pad;
    }
    return 0.0f;
  }

  enum class IntrinsicMeasureMode : std::uint8_t {
    FlexLinear = 0,
    FlexGridCross = 1,
    FlexWrappedCross = 2,
  };

  struct IntrinsicMeasureFrame {
    size_t childBegin = 0;
    size_t childEnd = 0;
    size_t childCursor = 0;
    size_t colIdx = 0;
    size_t lines = 0;
    UIFlexComponent flex{};
    float pad = 0.0f;
    float accum = 0.0f;
    float curMain = 0.0f;
    float lineMax = 0.0f;
    float pendingMain = 0.0f;
    float availMain = 0.0f;
    IntrinsicMeasureMode mode = IntrinsicMeasureMode::FlexLinear;
    bool isHorizontal = false;
    bool isRow = false;
    bool sameAxis = false;
    bool waitingSecondAxis = false;
  };

  float LegacyFixedAxisSize(Registry* registry, const Entity entity, const bool isHorizontal) const {
    if (registry->HasComponent<UIAnchorComponent>(entity)) {
      const auto a = ScaledAnchor(registry->GetComponent<UIAnchorComponent>(entity), ui_scale_);
      const float frac = isHorizontal ? (a.anchorRight - a.anchorLeft) : (a.anchorBottom - a.anchorTop);
      const float span = isHorizontal ? (a.offsetRight - a.offsetLeft) : (a.offsetBottom - a.offsetTop);
      if (frac == 0.0f && span > 0.0f) return span;
    }
    if (registry->HasComponent<SquarePrimitiveComponent>(entity)) {
      const auto& s = registry->GetComponent<SquarePrimitiveComponent>(entity);
      const float dim = isHorizontal ? s.width : s.height;
      if (dim > 0.0f) return dim * ui_scale_;
    }
    return 0.0f;
  }

  std::optional<float> TryMeasureExplicitNodeAxis(Registry* registry, const Entity entity,
                                                  const bool isHorizontal) const {
    if (registry->HasComponent<UILayoutBoxComponent>(entity)) {
      const auto box = ScaledBox(registry->GetComponent<UILayoutBoxComponent>(entity), ui_scale_);
      const UIUnit unit = isHorizontal ? box.widthUnit : box.heightUnit;
      const float val = isHorizontal ? box.width : box.height;
      if (unit == UIUnit::Px && val > 0.0f) return val;
    }
    const float legacy = LegacyFixedAxisSize(registry, entity, isHorizontal);
    if (legacy > 0.0f) return legacy;
    return std::nullopt;
  }

  static bool ResolveChildMeasureAxis(const IntrinsicMeasureFrame& frame) {
    if (frame.mode == IntrinsicMeasureMode::FlexGridCross) {
      return !frame.isRow;
    }
    if (frame.mode == IntrinsicMeasureMode::FlexWrappedCross) {
      return frame.waitingSecondAxis ? !frame.isRow : frame.isRow;
    }
    return frame.isHorizontal;
  }

  bool PushIntrinsicFrameOrResolve(Registry* registry, const Entity entity, const bool isHorizontal,
                                   float& outImmediate) const {
    if (!registry->HasComponent<UIFlexComponent>(entity)) {
      outImmediate = MeasureLeafIntrinsicAxis(registry, entity, isHorizontal);
      return true;
    }
    const auto flex = ScaledFlex(registry->GetComponent<UIFlexComponent>(entity), ui_scale_);
    const float pad = isHorizontal ? (flex.paddingLeft + flex.paddingRight) : (flex.paddingTop + flex.paddingBottom);
    const size_t childBegin = measure_children_scratch_.size();
    registry->ForEachChild(entity, [&](const Entity child) {
      if (IsEntityVisible(registry, child) && !IsOverlayPortal(registry, child)) {
        measure_children_scratch_.push_back(child);
      }
    });
    const size_t childEnd = measure_children_scratch_.size();
    if (childBegin == childEnd) {
      outImmediate = MeasureLeafIntrinsicAxis(registry, entity, isHorizontal) + pad;
      return true;
    }

    IntrinsicMeasureFrame frame{};
    frame.childBegin = childBegin;
    frame.childEnd = childEnd;
    frame.childCursor = childBegin;
    frame.flex = flex;
    frame.pad = pad;
    frame.isHorizontal = isHorizontal;
    frame.isRow = (flex.direction == FlexDirection::Row);
    frame.sameAxis = (frame.isRow == isHorizontal);
    if (!frame.sameAxis && flex.columns > 0) {
      frame.mode = IntrinsicMeasureMode::FlexGridCross;
    } else if (!frame.sameAxis && flex.wrap) {
      frame.mode = IntrinsicMeasureMode::FlexWrappedCross;
      frame.availMain = ResolveWrapContainerMain(registry, entity, flex, frame.isRow);
    } else {
      frame.mode = IntrinsicMeasureMode::FlexLinear;
    }
    measure_stack_scratch_.push_back(frame);
    return false;
  }

  void ConsumeGridChildMeasurement(Registry* registry, IntrinsicMeasureFrame& frame, const Entity child,
                                   const float childNatural) const {
    const auto cols = static_cast<size_t>(std::max<std::uint16_t>(1, frame.flex.columns));
    const float cCross = childNatural + MarginCross(registry, child, frame.isRow);
    frame.lineMax = std::max(frame.lineMax, cCross);
    ++frame.colIdx;
    if (frame.colIdx == cols) {
      frame.accum += frame.lineMax;
      ++frame.lines;
      frame.lineMax = 0.0f;
      frame.colIdx = 0;
    }
    ++frame.childCursor;
  }

  void ConsumeWrappedChildMeasurement(Registry* registry, IntrinsicMeasureFrame& frame, const Entity child,
                                      const float childNatural) const {
    if (!frame.waitingSecondAxis) {
      frame.pendingMain = childNatural + MarginMain(registry, child, frame.isRow);
      frame.waitingSecondAxis = true;
      return;
    }
    const float cMain = frame.pendingMain;
    const float cCross = childNatural + MarginCross(registry, child, frame.isRow);
    const float needed = (frame.curMain > 0.0f) ? (frame.curMain + frame.flex.gap + cMain) : cMain;
    if (frame.availMain > 0.0f && frame.curMain > 0.0f && needed > frame.availMain) {
      frame.accum += frame.lineMax;
      ++frame.lines;
      frame.curMain = cMain;
      frame.lineMax = cCross;
    } else {
      frame.curMain = needed;
      frame.lineMax = std::max(frame.lineMax, cCross);
    }
    frame.waitingSecondAxis = false;
    ++frame.childCursor;
  }

  void ConsumeChildMeasurement(Registry* registry, IntrinsicMeasureFrame& frame, const float childNatural) const {
    const Entity child = measure_children_scratch_[frame.childCursor];
    if (frame.mode == IntrinsicMeasureMode::FlexGridCross) {
      ConsumeGridChildMeasurement(registry, frame, child, childNatural);
      return;
    }
    if (frame.mode == IntrinsicMeasureMode::FlexWrappedCross) {
      ConsumeWrappedChildMeasurement(registry, frame, child, childNatural);
      return;
    }
    const float childSize = childNatural + MarginMain(registry, child, frame.isHorizontal);
    frame.accum = frame.sameAxis ? (frame.accum + childSize) : std::max(frame.accum, childSize);
    ++frame.childCursor;
  }

  static float FinalizeIntrinsicFrame(const IntrinsicMeasureFrame& frame) {
    const size_t visCount = frame.childEnd - frame.childBegin;
    if (frame.mode == IntrinsicMeasureMode::FlexLinear) {
      float total = frame.accum;
      if (frame.sameAxis && visCount > 1) {
        total += frame.flex.gap * static_cast<float>(visCount - 1);
      }
      return total + frame.pad;
    }
    float totalCross = frame.accum;
    size_t lines = frame.lines;
    const bool hasOpenLine = (frame.mode == IntrinsicMeasureMode::FlexGridCross)
                                 ? (frame.colIdx > 0)
                                 : (frame.lineMax > 0.0f || frame.curMain > 0.0f);
    if (hasOpenLine) {
      totalCross += frame.lineMax;
      ++lines;
    }
    if (lines > 1) {
      totalCross += frame.flex.EffectiveCrossGap() * static_cast<float>(lines - 1);
    }
    return totalCross + frame.pad;
  }

  // Iterative post-order intrinsic content measurement for auto-sized UI subtrees.
  float MeasureIntrinsicAxis(Registry* registry, const Entity entity, const bool isHorizontal) const {
    measure_stack_scratch_.clear();
    measure_children_scratch_.clear();

    float rootResult = 0.0f;
    if (PushIntrinsicFrameOrResolve(registry, entity, isHorizontal, rootResult)) {
      return rootResult;
    }

    while (!measure_stack_scratch_.empty()) {
      IntrinsicMeasureFrame& top = measure_stack_scratch_.back();
      if (top.childCursor >= top.childEnd) {
        const float finishedValue = FinalizeIntrinsicFrame(top);
        measure_children_scratch_.resize(top.childBegin);
        measure_stack_scratch_.pop_back();
        if (measure_stack_scratch_.empty()) {
          return finishedValue;
        }
        ConsumeChildMeasurement(registry, measure_stack_scratch_.back(), finishedValue);
        continue;
      }

      const Entity child = measure_children_scratch_[top.childCursor];
      const bool childAxis = ResolveChildMeasureAxis(top);
      if (const auto explicitSize = TryMeasureExplicitNodeAxis(registry, child, childAxis); explicitSize.has_value()) {
        ConsumeChildMeasurement(registry, top, *explicitSize);
        continue;
      }

      float immediateVal = 0.0f;
      if (PushIntrinsicFrameOrResolve(registry, child, childAxis, immediateVal)) {
        ConsumeChildMeasurement(registry, measure_stack_scratch_.back(), immediateVal);
      }
    }
    return 0.0f;
  }

  // Natural size resolution falling back to iterative MeasureIntrinsicAxis when no explicit size is set.
  float MeasureNodeNaturalAxis(Registry* registry, const Entity entity, const bool isHorizontal) const {
    if (const auto explicitSize = TryMeasureExplicitNodeAxis(registry, entity, isHorizontal);
        explicitSize.has_value()) {
      return *explicitSize;
    }
    return MeasureIntrinsicAxis(registry, entity, isHorizontal);
  }

  float ResolveChildFlexWeight(Registry* registry, const Entity child, const bool isRow) const {
    if (registry->HasComponent<UILayoutBoxComponent>(child)) {
      const auto& box = registry->GetComponent<UILayoutBoxComponent>(child);
      const UIUnit unit = isRow ? box.widthUnit : box.heightUnit;
      const float val = isRow ? box.width : box.height;
      if (unit == UIUnit::Fr) return std::max(0.0f, val > 0.0f ? val : 1.0f);
      return 0.0f;
    }
    return (DesiredMainSize(registry, child, isRow, 0.0f) <= 0.0f) ? 1.0f : 0.0f;
  }

  float ResolveBoxAxisSize(Registry* registry, const Entity child, const bool isHorizontal, const float avail,
                           const float autoFallback) const {
    static constexpr float kPercentScale = 0.01f;
    const auto box = ScaledBox(registry->GetComponent<UILayoutBoxComponent>(child), ui_scale_);
    const UIUnit unit = isHorizontal ? box.widthUnit : box.heightUnit;
    const float val = isHorizontal ? box.width : box.height;
    float resolved = autoFallback;
    if (unit == UIUnit::Px) {
      resolved = val;
    } else if (unit == UIUnit::Percent) {
      resolved = avail * val * kPercentScale;
    } else if (unit == UIUnit::Auto) {
      const float intrinsic = MeasureIntrinsicAxis(registry, child, isHorizontal);
      resolved = (intrinsic > 0.0f) ? intrinsic : autoFallback;
    }
    return ClampBoxAxis(registry, child, isHorizontal, resolved, avail);
  }

  float DesiredCrossSize(Registry* registry, const Entity child, const bool isRow, const float availCross) const {
    const bool isHorizontal = !isRow;
    if (registry->HasComponent<UILayoutBoxComponent>(child)) {
      return ResolveBoxAxisSize(registry, child, isHorizontal, availCross, availCross);
    }
    const float legacy = LegacyFixedAxisSize(registry, child, isHorizontal);
    return (legacy > 0.0f) ? legacy : availCross;
  }

  float DesiredMainSize(Registry* registry, const Entity child, const bool isRow, const float availMain) const {
    if (registry->HasComponent<UILayoutBoxComponent>(child)) {
      const auto& box = registry->GetComponent<UILayoutBoxComponent>(child);
      const UIUnit unit = isRow ? box.widthUnit : box.heightUnit;
      if (unit == UIUnit::Fr) return 0.0f;
      return ResolveBoxAxisSize(registry, child, isRow, availMain, 0.0f);
    }
    return LegacyFixedAxisSize(registry, child, isRow);
  }

  static void ApplyChildClipAndLayer(Registry* registry, const Entity child, const UIRectComponent& parentRect,
                                     UIRectComponent& childRect) {
    childRect.layer = parentRect.layer;
    childRect.clipId = parentRect.clipId;
    if (registry->HasComponent<UIZIndexComponent>(child)) {
      childRect.layer += registry->GetComponent<UIZIndexComponent>(child).z;
    }
    if (!registry->HasComponent<UIClipComponent>(child)) return;
    auto& clip = registry->GetComponent<UIClipComponent>(child);
    if (!clip.enabled) return;

    SDL_Rect selfRect{static_cast<int>(std::floor(childRect.left)), static_cast<int>(std::floor(childRect.top)),
                      std::max(0, static_cast<int>(std::ceil(childRect.Width()))),
                      std::max(0, static_cast<int>(std::ceil(childRect.Height())))};
    if (auto* rq = registry->TryGet<RenderQueue>()) {
      if (parentRect.clipId != 0) {
        if (const SDL_Rect* parentClip = rq->GetClipRect(parentRect.clipId)) {
          selfRect = octarine::ui::IntersectRects(*parentClip, selfRect);
        }
      }
      clip.resolvedClip = selfRect;
      clip.clipId = rq->RegisterClipRect(selfRect);
      childRect.clipId = clip.clipId;
    } else {
      clip.resolvedClip = selfRect;
    }
    childRect.layer += 1;
  }

  static void ComputeMainStartAndStep(const UIFlexComponent& flex, const size_t count, const float availMain,
                                      const float usedMain, const float innerStart, const bool hasFlex,
                                      float& outCursor, float& outGap) {
    static constexpr float kHalf = 0.5f;
    outCursor = innerStart;
    outGap = flex.gap;
    if (hasFlex || count == 0) return;

    const float extraMain = std::max(0.0f, availMain - usedMain);
    if (flex.justify == FlexAlign::Center) {
      outCursor += extraMain * kHalf;
    } else if (flex.justify == FlexAlign::End) {
      outCursor += extraMain;
    } else if (flex.justify == FlexAlign::SpaceBetween && count > 1) {
      outGap = flex.gap + extraMain / static_cast<float>(count - 1);
    } else if (flex.justify == FlexAlign::SpaceAround && count > 0) {
      const float slot = extraMain / static_cast<float>(count);
      outCursor += slot * kHalf;
      outGap = flex.gap + slot;
    }
  }

  static bool HasExplicitCrossSize(Registry* registry, const Entity child, const bool isRow) {
    if (!registry->HasComponent<UILayoutBoxComponent>(child)) return false;
    const auto& box = registry->GetComponent<UILayoutBoxComponent>(child);
    const UIUnit unit = isRow ? box.heightUnit : box.widthUnit;
    return unit == UIUnit::Px || unit == UIUnit::Percent;
  }

  UIRectComponent BuildFlexChildRect(Registry* registry, const Entity child, const UIRectComponent& parentRect,
                                     const UIFlexComponent& flex, const bool isRow, const float cursor,
                                     const float mainSpan, const float crossOrigin, const float availCross) const {
    static constexpr float kHalf = 0.5f;
    float mLeft = 0.0f;
    float mTop = 0.0f;
    float mRight = 0.0f;
    float mBottom = 0.0f;
    if (registry->HasComponent<UILayoutBoxComponent>(child)) {
      const auto b = ScaledBox(registry->GetComponent<UILayoutBoxComponent>(child), ui_scale_);
      mLeft = b.marginLeft;
      mTop = b.marginTop;
      mRight = b.marginRight;
      mBottom = b.marginBottom;
    }
    const float crossMargin = isRow ? (mTop + mBottom) : (mLeft + mRight);
    const float effAvailCross = std::max(0.0f, availCross - crossMargin);
    float crossStart = crossOrigin + (isRow ? mTop : mLeft);
    float crossSpan = effAvailCross;

    if (flex.align != FlexAlign::Stretch) {
      crossSpan = std::min(effAvailCross, DesiredCrossSize(registry, child, isRow, effAvailCross));
      const float slack = effAvailCross - crossSpan;
      if (flex.align == FlexAlign::Center) {
        crossStart += slack * kHalf;
      } else if (flex.align == FlexAlign::End) {
        crossStart += slack;
      }
    } else if (HasExplicitCrossSize(registry, child, isRow)) {
      crossSpan = DesiredCrossSize(registry, child, isRow, effAvailCross);
    } else {
      crossSpan = ClampBoxAxis(registry, child, !isRow, effAvailCross, effAvailCross);
    }

    UIRectComponent childRect = parentRect;
    if (isRow) {
      childRect.left = cursor + mLeft;
      childRect.right = childRect.left + mainSpan;
      childRect.top = crossStart;
      childRect.bottom = crossStart + crossSpan;
    } else {
      childRect.top = cursor + mTop;
      childRect.bottom = childRect.top + mainSpan;
      childRect.left = crossStart;
      childRect.right = crossStart + crossSpan;
    }
    childRect = SnapRect(childRect);
    ApplyChildClipAndLayer(registry, child, parentRect, childRect);
    return childRect;
  }

  void ComputeFlexMainSizes(Registry* registry, const std::vector<Entity>& children, const bool isRow,
                            const float availMain, const float totalGaps, std::vector<float>& mainSizes,
                            std::vector<float>& weightsScratch, float& outUsedMain, bool& outHasFlex) const {
    const size_t n = children.size();
    float fixedSum = 0.0f;
    float totalWeight = 0.0f;
    weightsScratch.assign(n, 0.0f);
    for (size_t i = 0; i < n; ++i) {
      const float mSpan = MarginMain(registry, children[i], isRow);
      weightsScratch[i] = ResolveChildFlexWeight(registry, children[i], isRow);
      if (weightsScratch[i] > 0.0f) {
        totalWeight += weightsScratch[i];
        fixedSum += mSpan;
      } else {
        mainSizes[i] = DesiredMainSize(registry, children[i], isRow, availMain);
        fixedSum += mainSizes[i] + mSpan;
      }
    }

    const float remaining = std::max(0.0f, availMain - fixedSum - totalGaps);
    outUsedMain = totalGaps;
    for (size_t i = 0; i < n; ++i) {
      if (weightsScratch[i] > 0.0f && totalWeight > 0.0f) {
        const float rawShare = remaining * (weightsScratch[i] / totalWeight);
        mainSizes[i] = ClampBoxAxis(registry, children[i], isRow, rawShare, availMain);
      }
      outUsedMain += mainSizes[i] + MarginMain(registry, children[i], isRow);
    }
    outHasFlex = (totalWeight > 0.0f);
  }

  static void UpdateFlexScrollOffsets(Registry* registry, const Entity parent, const bool isRow, const float vpW,
                                      const float vpH, const float usedMain, float& scrollOffsetX,
                                      float& scrollOffsetY) {
    if (!registry->HasComponent<UIScrollComponent>(parent)) return;
    auto& scroll = registry->GetComponent<UIScrollComponent>(parent);
    scroll.contentWidth = isRow ? usedMain : vpW;
    scroll.contentHeight = isRow ? vpH : usedMain;
    scroll.ClampToViewport(vpW, vpH);
    scrollOffsetX = scroll.scrollHorizontal ? scroll.scrollX : 0.0f;
    scrollOffsetY = scroll.scrollVertical ? scroll.scrollY : 0.0f;
  }

  struct WrappedChildPlacement {
    Entity child{};
    float mainStart = 0.0f;
    float mainSpan = 0.0f;
    float crossStart = 0.0f;
    float lineCrossSpan = 0.0f;
  };

  float ResolveWrappedChildCrossSpan(Registry* registry, const Entity child, const bool isRow,
                                     const float availCross) const {
    const float natural = MeasureNodeNaturalAxis(registry, child, !isRow);
    if (natural > 0.0f) return natural;
    return DesiredCrossSize(registry, child, isRow, availCross);
  }

  void BuildGridPlacements(Registry* registry, const std::vector<Entity>& children, const UIFlexComponent& flex,
                           const bool isRow, const float availMain, const float availCross,
                           std::vector<WrappedChildPlacement>& outPlacements, float& outTotalCross) const {
    const auto cols = static_cast<size_t>(std::max<std::uint16_t>(1, flex.columns));
    const float totalMainGaps = (cols > 1) ? flex.gap * static_cast<float>(cols - 1) : 0.0f;
    const float cellMain = std::max(0.0f, (availMain - totalMainGaps) / static_cast<float>(cols));
    const float crossGap = flex.EffectiveCrossGap();

    float crossCursor = 0.0f;
    for (size_t i = 0; i < children.size(); i += cols) {
      const size_t end = std::min(children.size(), i + cols);
      float lineMaxCross = 0.0f;
      for (size_t j = i; j < end; ++j) {
        const float cCross = ResolveWrappedChildCrossSpan(registry, children[j], isRow, availCross) +
                             MarginCross(registry, children[j], isRow);
        lineMaxCross = std::max(lineMaxCross, cCross);
      }
      for (size_t j = i; j < end; ++j) {
        const size_t colIdx = j - i;
        const Entity child = children[j];
        const float mSpan = MarginMain(registry, child, isRow);
        const float desired = DesiredMainSize(registry, child, isRow, cellMain);
        const float childMain = (desired > 0.0f) ? desired : std::max(0.0f, cellMain - mSpan);
        const float mainPos = static_cast<float>(colIdx) * (cellMain + flex.gap);
        outPlacements.push_back(WrappedChildPlacement{child, mainPos, childMain, crossCursor, lineMaxCross});
      }
      crossCursor += lineMaxCross;
      if (end < children.size()) crossCursor += crossGap;
    }
    outTotalCross = crossCursor;
  }

  void BuildFlexWrapPlacements(Registry* registry, const std::vector<Entity>& children, const UIFlexComponent& flex,
                               const bool isRow, const float availMain, const float availCross,
                               std::vector<WrappedChildPlacement>& outPlacements, float& outTotalCross) const {
    const float crossGap = flex.EffectiveCrossGap();
    float crossCursor = 0.0f;
    size_t idx = 0;
    while (idx < children.size()) {
      size_t lineEnd = idx;
      float lineMain = 0.0f;
      float lineMaxCross = 0.0f;
      while (lineEnd < children.size()) {
        const Entity ch = children[lineEnd];
        const float cMain = DesiredMainSize(registry, ch, isRow, availMain);
        const float mMain = MarginMain(registry, ch, isRow);
        const float step = (lineEnd > idx ? flex.gap : 0.0f) + cMain + mMain;
        if (lineEnd > idx && availMain > 0.0f && (lineMain + step) > availMain) {
          break;
        }
        lineMain += step;
        const float cCross =
            ResolveWrappedChildCrossSpan(registry, ch, isRow, availCross) + MarginCross(registry, ch, isRow);
        lineMaxCross = std::max(lineMaxCross, cCross);
        ++lineEnd;
      }

      float mainCursor = 0.0f;
      float stepGap = flex.gap;
      ComputeMainStartAndStep(flex, lineEnd - idx, availMain, lineMain, 0.0f, false, mainCursor, stepGap);
      for (size_t j = idx; j < lineEnd; ++j) {
        const Entity ch = children[j];
        const float cMain = DesiredMainSize(registry, ch, isRow, availMain);
        outPlacements.push_back(WrappedChildPlacement{ch, mainCursor, cMain, crossCursor, lineMaxCross});
        mainCursor += cMain + MarginMain(registry, ch, isRow) + stepGap;
      }
      crossCursor += lineMaxCross;
      if (lineEnd < children.size()) crossCursor += crossGap;
      idx = lineEnd;
    }
    outTotalCross = crossCursor;
  }

  struct FlexInnerViewport {
    float innerLeft = 0.0f;
    float innerTop = 0.0f;
    float vpW = 0.0f;
    float vpH = 0.0f;
    float availMain = 0.0f;
    float availCross = 0.0f;
    float mainStart = 0.0f;
    float crossStart = 0.0f;
  };

  static FlexInnerViewport ComputeFlexInnerViewport(const UIRectComponent& parentRect, const UIFlexComponent& flex,
                                                    const bool isRow) {
    const float innerLeft = parentRect.left + flex.paddingLeft;
    const float innerTop = parentRect.top + flex.paddingTop;
    const float innerRight = std::max(innerLeft, parentRect.right - flex.paddingRight);
    const float innerBottom = std::max(innerTop, parentRect.bottom - flex.paddingBottom);
    const float vpW = innerRight - innerLeft;
    const float vpH = innerBottom - innerTop;
    return FlexInnerViewport{
        innerLeft,
        innerTop,
        vpW,
        vpH,
        isRow ? vpW : vpH,
        isRow ? vpH : vpW,
        isRow ? innerLeft : innerTop,
        isRow ? innerTop : innerLeft,
    };
  }

  void CollectVisibleFlexChildren(Registry* registry, const Entity parent, std::vector<Entity>& outChildren) const {
    registry->ForEachChild(parent, [&](const Entity child) {
      if (IsOverlayPortal(registry, child)) return;
      if (IsEntityVisible(registry, child)) {
        outChildren.push_back(child);
      } else {
        MarkSubtreeHidden(registry, child);
      }
    });
  }

  void ResolveWrappedOrGridChildren(Registry* registry, const Entity parent, const UIRectComponent& parentRect,
                                    const UIFlexComponent& flex, const std::vector<Entity>& children,
                                    std::vector<std::pair<Entity, UIRectComponent>>& pending) const {
    const bool isRow = (flex.direction == FlexDirection::Row);
    const FlexInnerViewport vp = ComputeFlexInnerViewport(parentRect, flex, isRow);

    wrapped_placements_scratch_.clear();
    wrapped_placements_scratch_.reserve(children.size());
    float totalCross = 0.0f;
    if (flex.columns > 0) {
      BuildGridPlacements(registry, children, flex, isRow, vp.availMain, vp.availCross, wrapped_placements_scratch_,
                          totalCross);
    } else {
      BuildFlexWrapPlacements(registry, children, flex, isRow, vp.availMain, vp.availCross, wrapped_placements_scratch_,
                              totalCross);
    }

    float scrollOffsetX = 0.0f;
    float scrollOffsetY = 0.0f;
    UpdateFlexScrollOffsets(registry, parent, !isRow, vp.vpW, vp.vpH, totalCross, scrollOffsetX, scrollOffsetY);

    const float mainOrigin = vp.mainStart - (isRow ? scrollOffsetX : scrollOffsetY);
    const float crossOrigin = vp.crossStart - (isRow ? scrollOffsetY : scrollOffsetX);
    for (const auto& pl : wrapped_placements_scratch_) {
      const UIRectComponent childRect =
          BuildFlexChildRect(registry, pl.child, parentRect, flex, isRow, mainOrigin + pl.mainStart, pl.mainSpan,
                             crossOrigin + pl.crossStart, pl.lineCrossSpan);
      WriteRect(registry, pl.child, childRect);
      pending.emplace_back(pl.child, childRect);
    }
  }

  void ResolveFlexChildren(Registry* registry, const Entity parent, const UIRectComponent& parentRect,
                           const UIFlexComponent& flex,
                           std::vector<std::pair<Entity, UIRectComponent>>& pending) const {
    flex_children_scratch_.clear();
    CollectVisibleFlexChildren(registry, parent, flex_children_scratch_);
    if (flex_children_scratch_.empty()) return;
    if (flex.wrap || flex.columns > 0) {
      ResolveWrappedOrGridChildren(registry, parent, parentRect, flex, flex_children_scratch_, pending);
      return;
    }

    const bool isRow = (flex.direction == FlexDirection::Row);
    const FlexInnerViewport vp = ComputeFlexInnerViewport(parentRect, flex, isRow);

    const size_t n = flex_children_scratch_.size();
    const float totalGaps = (n > 1) ? flex.gap * static_cast<float>(n - 1) : 0.0f;

    flex_sizes_scratch_.assign(n, 0.0f);
    float usedMain = 0.0f;
    bool hasFlex = false;
    ComputeFlexMainSizes(registry, flex_children_scratch_, isRow, vp.availMain, totalGaps, flex_sizes_scratch_,
                         flex_weights_scratch_, usedMain, hasFlex);

    float cursor = 0.0f;
    float stepGap = flex.gap;
    ComputeMainStartAndStep(flex, n, vp.availMain, usedMain, vp.mainStart, hasFlex, cursor, stepGap);

    float scrollOffsetX = 0.0f;
    float scrollOffsetY = 0.0f;
    UpdateFlexScrollOffsets(registry, parent, isRow, vp.vpW, vp.vpH, usedMain, scrollOffsetX, scrollOffsetY);

    const float mainScroll = isRow ? scrollOffsetX : scrollOffsetY;
    const float effCrossOrigin = vp.crossStart - (isRow ? scrollOffsetY : scrollOffsetX);
    for (size_t i = 0; i < n; ++i) {
      const Entity child = flex_children_scratch_[i];
      const UIRectComponent childRect =
          BuildFlexChildRect(registry, child, parentRect, flex, isRow, cursor - mainScroll, flex_sizes_scratch_[i],
                             effCrossOrigin, vp.availCross);
      WriteRect(registry, child, childRect);
      pending.emplace_back(child, childRect);
      cursor += flex_sizes_scratch_[i] + MarginMain(registry, child, isRow) + stepGap;
    }
  }

  static void ApplyNonFlexScrollOffset(Registry* registry, const Entity parent, UIRectComponent& childRect) {
    if (!registry->HasComponent<UIScrollComponent>(parent)) return;
    const auto& scroll = registry->GetComponent<UIScrollComponent>(parent);
    const float sx = scroll.scrollHorizontal ? scroll.scrollX : 0.0f;
    const float sy = scroll.scrollVertical ? scroll.scrollY : 0.0f;
    childRect.left -= sx;
    childRect.right -= sx;
    childRect.top -= sy;
    childRect.bottom -= sy;
  }

  UIRectComponent ResolveNonFlexChildRect(Registry* registry, const Entity parent, const Entity child,
                                          const UIRectComponent& parentRect) const {
    UIRectComponent childRect = parentRect;
    const float pw = parentRect.Width();
    const float ph = parentRect.Height();

    if (registry->HasComponent<UIAnchorComponent>(child)) {
      const auto anchor = ScaledAnchor(registry->GetComponent<UIAnchorComponent>(child), ui_scale_);
      childRect.left = parentRect.left + pw * anchor.anchorLeft + anchor.offsetLeft;
      childRect.top = parentRect.top + ph * anchor.anchorTop + anchor.offsetTop;
      childRect.right = parentRect.left + pw * anchor.anchorRight + anchor.offsetRight;
      childRect.bottom = parentRect.top + ph * anchor.anchorBottom + anchor.offsetBottom;
    }
    if (registry->HasComponent<UILayoutBoxComponent>(child)) {
      const auto box = ScaledBox(registry->GetComponent<UILayoutBoxComponent>(child), ui_scale_);
      if (box.widthUnit != UIUnit::Auto || box.marginLeft != 0.0f) {
        const float w = DesiredMainSize(registry, child, true, pw);
        childRect.left = parentRect.left + box.marginLeft;
        if (w > 0.0f) childRect.right = childRect.left + w;
      }
      if (box.heightUnit != UIUnit::Auto || box.marginTop != 0.0f) {
        const float h = DesiredMainSize(registry, child, false, ph);
        childRect.top = parentRect.top + box.marginTop;
        if (h > 0.0f) childRect.bottom = childRect.top + h;
      }
    }
    ApplyNonFlexScrollOffset(registry, parent, childRect);
    childRect = SnapRect(childRect);
    ApplyChildClipAndLayer(registry, child, parentRect, childRect);
    return childRect;
  }

  void ResolveChildren(Registry* registry, const Entity root, const UIRectComponent& rootRect) const {
    pending_scratch_.clear();
    pending_scratch_.emplace_back(root, rootRect);
    while (!pending_scratch_.empty()) {
      auto [parent, parentRect] = pending_scratch_.back();
      pending_scratch_.pop_back();
      if (registry->HasComponent<UIFlexComponent>(parent)) {
        const auto flex = ScaledFlex(registry->GetComponent<UIFlexComponent>(parent), ui_scale_);
        ResolveFlexChildren(registry, parent, parentRect, flex, pending_scratch_);
        continue;
      }
      registry->ForEachChild(parent, [&](const Entity child) {
        if (IsOverlayPortal(registry, child)) return;
        if (!IsEntityVisible(registry, child)) {
          MarkSubtreeHidden(registry, child);
          return;
        }
        const UIRectComponent childRect = ResolveNonFlexChildRect(registry, parent, child, parentRect);
        WriteRect(registry, child, childRect);
        pending_scratch_.emplace_back(child, childRect);
      });
    }
  }

  [[nodiscard]] bool IsPortalAnchorValidAndVisible(Registry* registry, const UIOverlayPortalComponent& portal,
                                                   UIRectComponent& outAnchorRect) const {
    if (portal.anchorEntity.GetId() == static_cast<std::uint32_t>(-1)) {
      return false;
    }
    if (!registry->IsAlive(portal.anchorEntity) || !registry->HasComponent<UIRectComponent>(portal.anchorEntity)) {
      return false;
    }
    outAnchorRect = registry->GetComponent<UIRectComponent>(portal.anchorEntity);
    return outAnchorRect.visible;
  }

  void ComputePortalSize(Registry* registry, const Entity portalEntity, const UIOverlayPortalComponent& portal,
                         const bool hasAnchor, const UIRectComponent& anchorRect, const float maxW, const float maxH,
                         float& outW, float& outH) const {
    float w = MeasureNodeNaturalAxis(registry, portalEntity, true);
    if (portal.matchAnchorWidth && hasAnchor) {
      w = std::max(w, anchorRect.Width());
    }
    if (w <= 0.0f) {
      w = hasAnchor ? std::max(80.0f * ui_scale_, anchorRect.Width()) : (120.0f * ui_scale_);
    }
    w = ClampBoxAxis(registry, portalEntity, true, w, maxW);
    outW = std::clamp(w, 1.0f, maxW);

    float h = MeasureNodeNaturalAxis(registry, portalEntity, false);
    if (h <= 0.0f) {
      h = 32.0f * ui_scale_;
    }
    h = ClampBoxAxis(registry, portalEntity, false, h, maxH);
    outH = std::clamp(h, 1.0f, maxH);
  }

  void ComputePortalPosition(const UIOverlayPortalComponent& portal, const bool hasAnchor,
                             const UIRectComponent& anchorRect, const float w, const float h, const float vpW,
                             const float vpH, float& outX, float& outY) const {
    const float margin = std::max(0.0f, portal.viewportMargin * ui_scale_);
    const float ox = portal.offsetX * ui_scale_;
    const float oy = portal.offsetY * ui_scale_;
    float x = ox;
    float y = oy;

    if (portal.anchorMode == UIOverlayAnchorMode::BelowOrAbove && hasAnchor) {
      x = anchorRect.left + ox;
      y = anchorRect.bottom + oy;
      if (y + h > vpH - margin && (anchorRect.top - oy - h) >= margin) {
        y = anchorRect.top - oy - h;
      }
    } else if (portal.anchorMode == UIOverlayAnchorMode::NearPointerOrAnchor) {
      if (portal.usePointerAnchor) {
        x = portal.pointerX + ox;
        y = portal.pointerY + oy;
      } else if (hasAnchor) {
        x = anchorRect.left + ox;
        y = anchorRect.bottom + oy;
        if (y + h > vpH - margin && (anchorRect.top - oy - h) >= margin) {
          y = anchorRect.top - oy - h;
        }
      }
    }

    const float maxX = std::max(margin, vpW - margin - w);
    const float maxY = std::max(margin, vpH - margin - h);
    outX = std::clamp(x, margin, maxX);
    outY = std::clamp(y, margin, maxY);
  }

  void ResolveSingleOverlayPortal(Registry* registry, const Entity portalEntity, const UIOverlayPortalComponent& portal,
                                  const float vpW, const float vpH) const {
    if (!portal.active || !IsEntityVisible(registry, portalEntity)) {
      MarkSubtreeHidden(registry, portalEntity);
      return;
    }

    UIRectComponent anchorRect{};
    const bool hasAnchor = IsPortalAnchorValidAndVisible(registry, portal, anchorRect);
    if (portal.anchorEntity.GetId() != static_cast<std::uint32_t>(-1) && !hasAnchor) {
      MarkSubtreeHidden(registry, portalEntity);
      return;
    }

    const float margin = std::max(0.0f, portal.viewportMargin * ui_scale_);
    const float maxW = std::max(1.0f, vpW - 2.0f * margin);
    const float maxH = std::max(1.0f, vpH - 2.0f * margin);
    float w = 0.0f;
    float h = 0.0f;
    ComputePortalSize(registry, portalEntity, portal, hasAnchor, anchorRect, maxW, maxH, w, h);

    float x = 0.0f;
    float y = 0.0f;
    ComputePortalPosition(portal, hasAnchor, anchorRect, w, h, vpW, vpH, x, y);

    UIRectComponent portalRect{x, y, x + w, y + h, portal.overlayLayer};
    portalRect.clipId = 0;  // Never inherit ancestor clip rect
    portalRect.visible = true;
    if (registry->HasComponent<UIZIndexComponent>(portalEntity)) {
      portalRect.layer += registry->GetComponent<UIZIndexComponent>(portalEntity).z;
    }
    portalRect = SnapRect(portalRect);

    UIRectComponent childParentRect = portalRect;
    if (registry->HasComponent<UIClipComponent>(portalEntity)) {
      auto& clip = registry->GetComponent<UIClipComponent>(portalEntity);
      if (clip.enabled) {
        SDL_Rect selfRect{static_cast<int>(std::floor(portalRect.left)), static_cast<int>(std::floor(portalRect.top)),
                          std::max(0, static_cast<int>(std::ceil(portalRect.Width()))),
                          std::max(0, static_cast<int>(std::ceil(portalRect.Height())))};
        clip.resolvedClip = selfRect;
        if (auto* rq = registry->TryGet<RenderQueue>()) {
          clip.clipId = rq->RegisterClipRect(selfRect);
          childParentRect.clipId = clip.clipId;
        }
        childParentRect.layer += 1;
      }
    }

    WriteRect(registry, portalEntity, portalRect);
    ResolveChildren(registry, portalEntity, childParentRect);
  }

  void ResolveOverlayPortals(Registry* registry, const GameConfig& gameConfig) const {
    if (!portalQuery_) return;
    portalQuery_->Update();
    const float vpW = static_cast<float>(std::max(1, gameConfig.windowWidth));
    const float vpH = static_cast<float>(std::max(1, gameConfig.windowHeight));
    portals_scratch_.clear();
    portalQuery_->ForEach([&](const Entity entity, const UIOverlayPortalComponent& portal) {
      portals_scratch_.emplace_back(entity, portal);
    });
    for (const auto& [entity, portal] : portals_scratch_) {
      ResolveSingleOverlayPortal(registry, entity, portal, vpW, vpH);
    }
  }

  std::unique_ptr<CanvasQuery> canvasQuery_{};
  std::unique_ptr<PortalQuery> portalQuery_{};
  mutable float ui_scale_ = 1.0f;
  mutable std::uint64_t frame_gen_ = 0;
  mutable std::unordered_map<std::uint64_t, std::uint64_t> resolved_frame_{};
  mutable std::vector<std::pair<Entity, UIRectComponent>> canvases_scratch_{};
  mutable std::vector<std::pair<Entity, UIOverlayPortalComponent>> portals_scratch_{};
  mutable std::vector<std::pair<Entity, UIRectComponent>> pending_scratch_{};
  mutable std::vector<Entity> hidden_stack_scratch_{};
  mutable std::vector<IntrinsicMeasureFrame> measure_stack_scratch_{};
  mutable std::vector<Entity> measure_children_scratch_{};
  mutable std::vector<Entity> flex_children_scratch_{};
  mutable std::vector<float> flex_sizes_scratch_{};
  mutable std::vector<float> flex_weights_scratch_{};
  mutable std::vector<WrappedChildPlacement> wrapped_placements_scratch_{};
};
