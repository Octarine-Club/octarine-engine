#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace octarine {

// Construct a std::filesystem::path from a UTF-8 encoded std::string_view.
// Avoids deprecated std::filesystem::u8path and works even on Windows hosts without
// an activeCodePage=UTF-8 application manifest (where std::filesystem::path(std::string)
// interprets bytes using the legacy ANSI code page).
[[nodiscard]] inline std::filesystem::path Utf8Path(std::string_view sv) {
  if (sv.empty()) {
    return {};
  }
  return std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(sv.data()), sv.size()));
}

// Convert a std::filesystem::path to a UTF-8 encoded std::string (native separators).
[[nodiscard]] inline std::string PathToUtf8(const std::filesystem::path& p) {
  const std::u8string u8 = p.u8string();
  return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

// Convert a std::filesystem::path to a UTF-8 encoded std::string with forward-slash separators.
[[nodiscard]] inline std::string PathToGenericUtf8(const std::filesystem::path& p) {
  const std::u8string u8 = p.generic_u8string();
  return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

}  // namespace octarine
