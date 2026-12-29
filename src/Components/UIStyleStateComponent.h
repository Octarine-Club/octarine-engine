#pragma once

#include <cstdint>
#include <type_traits>

#include "General/Color.h"

struct UIStylePatch {
  octarine::Color bgColor{0, 0, 0, 0};
  octarine::Color borderColor{0, 0, 0, 0};
  octarine::Color textColor{0, 0, 0, 0};
  std::uint8_t opacity = 255;
  std::uint8_t flags = 0;
  std::uint8_t borderWidth = 0;
  std::uint8_t reserved = 0;

  static constexpr std::uint8_t kHasBg = 1u << 0u;
  static constexpr std::uint8_t kHasBorder = 1u << 1u;
  static constexpr std::uint8_t kHasText = 1u << 2u;
  static constexpr std::uint8_t kHasOpacity = 1u << 3u;
  static constexpr std::uint8_t kHasBorderWidth = 1u << 4u;

  [[nodiscard]] bool HasBg() const noexcept { return (flags & kHasBg) != 0; }
  [[nodiscard]] bool HasBorder() const noexcept { return (flags & kHasBorder) != 0; }
  [[nodiscard]] bool HasText() const noexcept { return (flags & kHasText) != 0; }
  [[nodiscard]] bool HasOpacity() const noexcept { return (flags & kHasOpacity) != 0; }
  [[nodiscard]] bool HasBorderWidth() const noexcept { return (flags & kHasBorderWidth) != 0; }

  void SetBg(const octarine::Color c) noexcept {
    bgColor = c;
    flags |= kHasBg;
  }
  void SetBorder(const octarine::Color c) noexcept {
    borderColor = c;
    flags |= kHasBorder;
  }
  void SetText(const octarine::Color c) noexcept {
    textColor = c;
    flags |= kHasText;
  }
  void SetOpacity(const std::uint8_t a) noexcept {
    opacity = a;
    flags |= kHasOpacity;
  }
  void SetBorderWidth(const std::uint8_t w) noexcept {
    borderWidth = w;
    flags |= kHasBorderWidth;
  }
};

static_assert(std::is_trivially_copyable_v<UIStylePatch>);
static_assert(sizeof(UIStylePatch) == 16);

struct UIStyleStateComponent {
  UIStylePatch hover{};
  UIStylePatch press{};
  UIStylePatch focus{};
  UIStylePatch checked{};
  UIStylePatch checkedHover{};
  UIStylePatch checkedPress{};
  UIStylePatch disabled{};
};

static_assert(std::is_trivially_copyable_v<UIStyleStateComponent>);
static_assert(sizeof(UIStyleStateComponent) == 112);
