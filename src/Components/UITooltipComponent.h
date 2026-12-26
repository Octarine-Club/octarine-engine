#pragma once

#include <string>

#include "ECS/Entity.h"

// Declarative tooltip trigger state attached to any UI element.
// Managed by UIButtonSystem::TickTooltips: reveals the linked UIOverlayPortalComponent after
// hover delay or immediately when focused via keyboard/gamepad navigation.
struct UITooltipComponent {
  Entity portalEntity{static_cast<EcsId>(-1)};
  Entity labelEntity{static_cast<EcsId>(-1)};
  std::string text{};
  float delaySeconds = 0.35f;
  float hoverTimer = 0.0f;
  bool isVisible = false;
  bool triggeredByFocus = false;
  bool showOnFocus = true;
};
