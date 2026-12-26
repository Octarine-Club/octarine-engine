#pragma once

#include <cstdint>
#include <string>
#include <utility>

#include "EventBus/Event.h"

// Dispatched by FrameLoop on SDL_EVENT_TEXT_INPUT.
struct TextInputEvent : Event {
  std::string text{};
  explicit TextInputEvent(std::string t_text) : text(std::move(t_text)) {}
};

// Dispatched by FrameLoop on SDL_EVENT_TEXT_EDITING (IME preedit composition).
struct TextEditingEvent : Event {
  std::string text{};
  std::int32_t start = 0;
  std::int32_t length = 0;

  TextEditingEvent(std::string t_text, const std::int32_t t_start, const std::int32_t t_length)
      : text(std::move(t_text)), start(t_start), length(t_length) {}
};
