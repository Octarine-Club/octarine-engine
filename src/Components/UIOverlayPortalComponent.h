#pragma once

#include <cstdint>
#include <type_traits>

#include "ECS/Entity.h"

enum class UIOverlayAnchorMode : std::uint8_t {
  BelowOrAbove = 0,         // Dropdown menus: below anchor, flips above when clipped at bottom
  NearPointerOrAnchor = 1,  // Tooltips: near pointer when hovered, or anchored to widget on focus
  Custom = 2,               // Explicit screen-space position via offsetX / offsetY
};

// Marks a UI subtree root as an unclipped overlay portal.
// UILayoutSystem excludes portal entities from normal parent flow and lays them out in a second
// pass at a top-most overlay layer with clipId = 0, clamped within viewport bounds.
struct UIOverlayPortalComponent {
  static constexpr int kDefaultDropdownLayer = 10000;
  static constexpr int kDefaultTooltipLayer = 12000;

  Entity anchorEntity{static_cast<EcsId>(-1)};
  float offsetX = 0.0f;
  float offsetY = 4.0f;
  float viewportMargin = 6.0f;
  int overlayLayer = kDefaultDropdownLayer;
  float pointerX = 0.0f;
  float pointerY = 0.0f;
  UIOverlayAnchorMode anchorMode = UIOverlayAnchorMode::BelowOrAbove;
  bool matchAnchorWidth = false;
  bool usePointerAnchor = false;
  bool active = false;
};

static_assert(std::is_trivially_copyable_v<UIOverlayPortalComponent>);
