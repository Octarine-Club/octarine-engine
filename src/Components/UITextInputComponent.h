#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <sol/sol.hpp>
#include <string>
#include <string_view>
#include <utility>

#include "ECS/Entity.h"
#include "General/Color.h"

// UTF-8 codepoint boundary helpers used by TextInput for multi-byte safe editing and caret movement.
namespace octarine::utf8 {

[[nodiscard]] inline bool IsContinuationByte(const char c) noexcept {
  return (static_cast<unsigned char>(c) & 0xC0U) == 0x80U;
}

[[nodiscard]] inline std::size_t PrevCodepointByteOffset(const std::string_view text, std::size_t bytePos) noexcept {
  if (bytePos == 0 || text.empty()) return 0;
  if (bytePos > text.size()) bytePos = text.size();
  --bytePos;
  while (bytePos > 0 && IsContinuationByte(text[bytePos])) {
    --bytePos;
  }
  return bytePos;
}

[[nodiscard]] inline std::size_t NextCodepointByteOffset(const std::string_view text, std::size_t bytePos) noexcept {
  if (bytePos >= text.size()) return text.size();
  ++bytePos;
  while (bytePos < text.size() && IsContinuationByte(text[bytePos])) {
    ++bytePos;
  }
  return bytePos;
}

[[nodiscard]] inline std::size_t CountCodepoints(const std::string_view text) noexcept {
  std::size_t count = 0;
  for (const char c : text) {
    if (!IsContinuationByte(c)) {
      ++count;
    }
  }
  return count;
}

[[nodiscard]] inline std::size_t ClampToCodepointBoundary(const std::string_view text, std::size_t bytePos) noexcept {
  if (bytePos >= text.size()) return text.size();
  while (bytePos > 0 && IsContinuationByte(text[bytePos])) {
    --bytePos;
  }
  return bytePos;
}

[[nodiscard]] inline std::string TruncateToCodepoints(const std::string_view text, const std::size_t maxCodepoints) {
  if (maxCodepoints == 0) return {};
  std::size_t count = 0;
  std::size_t pos = 0;
  while (pos < text.size() && count < maxCodepoints) {
    pos = NextCodepointByteOffset(text, pos);
    ++count;
  }
  return std::string(text.substr(0, pos));
}

}  // namespace octarine::utf8

// State for SDL3-native <TextInput> widgets.
struct UITextInputDisplay {
  std::string text{};
  octarine::Color color{240, 240, 248, 255};
};

struct UITextInputComponent {
  Entity textEntity{static_cast<EcsId>(-1)};
  std::string value{};
  std::string placeholder{};
  std::string compositionText{};
  std::int32_t compositionStart = 0;
  std::int32_t compositionLength = 0;
  std::size_t caretBytePos = 0;
  std::size_t selectionAnchorBytePos = 0;
  std::size_t maxLength = 0;  // Maximum UTF-8 codepoints (0 = unlimited)
  float caretBlinkTimer = 0.0f;
  bool isFocused = false;
  bool isReadOnly = false;
  bool isPassword = false;
  octarine::Color textColor{240, 240, 248, 255};
  octarine::Color placeholderColor{150, 145, 165, 200};
  sol::protected_function onChangeCallback = sol::lua_nil;
  sol::protected_function onSubmitCallback = sol::lua_nil;

  [[nodiscard]] bool HasSelection() const noexcept { return selectionAnchorBytePos != caretBytePos; }

  [[nodiscard]] std::pair<std::size_t, std::size_t> SelectionRange() const noexcept {
    return caretBytePos <= selectionAnchorBytePos ? std::pair{caretBytePos, selectionAnchorBytePos}
                                                  : std::pair{selectionAnchorBytePos, caretBytePos};
  }

  void ClearSelection() noexcept { selectionAnchorBytePos = caretBytePos; }

  void ClampCaret() noexcept {
    caretBytePos = octarine::utf8::ClampToCodepointBoundary(value, caretBytePos);
    selectionAnchorBytePos = octarine::utf8::ClampToCodepointBoundary(value, selectionAnchorBytePos);
  }

  [[nodiscard]] UITextInputDisplay FormatDisplay() const {
    if (value.empty() && compositionText.empty() && !isFocused) {
      return {placeholder, placeholderColor};
    }
    std::string display = isPassword ? std::string(octarine::utf8::CountCodepoints(value), '*') : value;
    if (isFocused) {
      const std::size_t clampedCaret = std::min(caretBytePos, value.size());
      const std::size_t caretPos =
          isPassword ? std::min(octarine::utf8::CountCodepoints(std::string_view(value).substr(0, clampedCaret)),
                                display.size())
                     : clampedCaret;
      const std::string caretInsert = compositionText.empty() ? "|" : ("[" + compositionText + "]|");
      display.insert(caretPos, caretInsert);
    }
    return {std::move(display), textColor};
  }
};
