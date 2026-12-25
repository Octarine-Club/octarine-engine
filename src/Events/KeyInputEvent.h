#pragma once

#include <SDL3/SDL_keycode.h>
#include <SDL3/SDL_scancode.h>

#include "EventBus/Event.h"

struct KeyInputEvent : Event {
  SDL_Keycode inputKey;
  SDL_Keymod inputModifier;
  bool isPressed;
  SDL_Scancode scancode{SDL_SCANCODE_UNKNOWN};

  KeyInputEvent(const SDL_Keycode t_inputKey, const SDL_Keymod t_inputModifier, const bool t_isPressed,
                const SDL_Scancode t_scancode = SDL_SCANCODE_UNKNOWN)
      : inputKey(t_inputKey), inputModifier(t_inputModifier), isPressed(t_isPressed), scancode(t_scancode) {}
};
