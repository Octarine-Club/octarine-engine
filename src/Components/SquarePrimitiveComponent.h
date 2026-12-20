#pragma once

#include <cstdint>
#include <glm/glm.hpp>
#include <type_traits>

#include "General/BlendMode.h"
#include "General/Color.h"
#include "General/Constants.h"

struct SquarePrimitiveComponent {
  glm::vec2 position;
  int layer;
  float width;
  float height;
  float borderThickness = 0.0f;
  float cornerRadius = 0.0f;
  float fillRatio = 1.0f;
  octarine::Color color;  // a < 255 fades the square (with the default Blend mode)
  octarine::Color borderColor{Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max};
  octarine::Color trackColor{0, 0, 0, 0};
  bool isFixed;
  octarine::BlendMode blendMode = octarine::BlendMode::Blend;
  std::uint8_t materialId = 0;

  explicit SquarePrimitiveComponent(const glm::vec2 t_position = glm::vec2(0, 0), const int t_layer = 0,
                                    const float t_width = 0, const float t_height = 0,
                                    const octarine::Color t_color = {Constants::kUint8Max, Constants::kUint8Max,
                                                                     Constants::kUint8Max, Constants::kUint8Max},
                                    const bool t_isFixed = true)
      : position(t_position), layer(t_layer), width(t_width), height(t_height), color(t_color), isFixed(t_isFixed) {}
};

static_assert(std::is_trivially_copyable_v<SquarePrimitiveComponent>);
static_assert(sizeof(SquarePrimitiveComponent) == 48);
