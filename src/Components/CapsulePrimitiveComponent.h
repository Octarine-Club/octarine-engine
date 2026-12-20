#pragma once

#include <cstdint>
#include <glm/glm.hpp>
#include <type_traits>

#include "General/BlendMode.h"
#include "General/Color.h"
#include "General/Constants.h"

// `start` and `end` are local-space spine cap-center offsets relative to the entity's transform,
// scaled and rotated around the entity's pivot.
struct CapsulePrimitiveComponent {
  glm::vec2 start{0.0f, 0.0f};
  glm::vec2 end{0.0f, 0.0f};
  int layer{0};
  float radius{0.0f};
  float thickness{1.0f};  // Used when filled == false
  float fillRatio{1.0f};
  octarine::Color color{Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max};
  bool isFixed{true};
  bool filled{true};
  octarine::BlendMode blendMode{octarine::BlendMode::Blend};
  std::uint8_t materialId{0};

  explicit CapsulePrimitiveComponent(const glm::vec2 t_start = glm::vec2(0.0f, 0.0f),
                                     const glm::vec2 t_end = glm::vec2(0.0f, 0.0f), const int t_layer = 0,
                                     const float t_radius = 0.0f,
                                     const octarine::Color t_color = {Constants::kUint8Max, Constants::kUint8Max,
                                                                      Constants::kUint8Max, Constants::kUint8Max},
                                     const bool t_isFixed = true, const bool t_filled = true,
                                     const float t_thickness = 1.0f)
      : start(t_start),
        end(t_end),
        layer(t_layer),
        radius(t_radius),
        thickness(t_thickness),
        color(t_color),
        isFixed(t_isFixed),
        filled(t_filled) {}
};

static_assert(std::is_trivially_copyable_v<CapsulePrimitiveComponent>);
static_assert(sizeof(CapsulePrimitiveComponent) == 40);
