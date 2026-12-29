#pragma once

#include <cstdint>

namespace octarine {

// Mirror flags for sprite rendering. Bit layout matches SDL_FlipMode but the
// enum is backend-agnostic so component data doesn't depend on SDL headers.
enum class SpriteFlip : std::uint8_t {
  None = 0U,
  Horizontal = 1U << 0U,
  Vertical = 1U << 1U,
  Both = Horizontal | Vertical,
};

}  // namespace octarine
