#pragma once

#include <cstdint>
#include <string_view>

#include "EventBus/Event.h"

struct WindowLifecycleEvent : Event {
  enum class Reason : std::uint8_t {
    FocusLost,
    FocusGained,
    Minimized,
    Restored,
    Occluded,
    Exposed,
    OverlayOpened,
    OverlayClosed,
  };

  bool focused = true;
  bool minimized = false;
  bool occluded = false;
  bool overlayActive = false;
  Reason reason = Reason::FocusGained;

  WindowLifecycleEvent() = default;
  WindowLifecycleEvent(const bool t_focused, const bool t_minimized, const bool t_occluded, const bool t_overlayActive,
                       const Reason t_reason)
      : focused(t_focused),
        minimized(t_minimized),
        occluded(t_occluded),
        overlayActive(t_overlayActive),
        reason(t_reason) {}
};

[[nodiscard]] constexpr std::string_view WindowLifecycleReasonToString(
    const WindowLifecycleEvent::Reason reason) noexcept {
  switch (reason) {
    case WindowLifecycleEvent::Reason::FocusLost:
      return "focus_lost";
    case WindowLifecycleEvent::Reason::FocusGained:
      return "focus_gained";
    case WindowLifecycleEvent::Reason::Minimized:
      return "minimized";
    case WindowLifecycleEvent::Reason::Restored:
      return "restored";
    case WindowLifecycleEvent::Reason::Occluded:
      return "occluded";
    case WindowLifecycleEvent::Reason::Exposed:
      return "exposed";
    case WindowLifecycleEvent::Reason::OverlayOpened:
      return "overlay_opened";
    case WindowLifecycleEvent::Reason::OverlayClosed:
      return "overlay_closed";
  }
  return "unknown";
}
