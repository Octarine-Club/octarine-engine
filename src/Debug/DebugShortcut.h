#pragma once

#include <SDL3/SDL.h>

#include <string_view>

namespace octarine::debug {

struct ParsedDebugShortcut {
  bool valid = false;
  bool ctrl = false;
  bool shift = false;
  bool alt = false;
  SDL_Keycode key = SDLK_UNKNOWN;
  SDL_Scancode scancode = SDL_SCANCODE_UNKNOWN;
};

// Parses a menu shortcut string such as "F1", "~", "Ctrl+R", "Ctrl+1", or "Ctrl+Shift+S".
// "~" requires Shift + GraveAccent so it never collides with an unshifted "`" overlay toggle key.
[[nodiscard]] ParsedDebugShortcut ParseDebugShortcut(std::string_view spec);

// Matches an SDL key-down event against a parsed shortcut.
// On macOS, "Ctrl+" matches either Ctrl or Cmd/GUI; other platforms require Ctrl.
[[nodiscard]] bool MatchesDebugShortcut(const SDL_KeyboardEvent& event, const ParsedDebugShortcut& shortcut);

}  // namespace octarine::debug
