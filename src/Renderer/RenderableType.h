#pragma once

#include <cstdint>

enum class RenderableType : std::uint8_t {
  SPRITE = 0,
  SQUARE_PRIMITIVE = 1,
  CIRCLE_PRIMITIVE = 2,
  LINE_PRIMITIVE = 3,
  TRIANGLE_PRIMITIVE = 4,
  CAPSULE_PRIMITIVE = 5,
  TEXT = 6,
  TILE_CHUNK = 7,
  PARTICLE_BATCH = 8
};
