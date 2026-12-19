#pragma once

#include <cstdlib>
#include <optional>
#include <string>

namespace octarine {

// Portable environment variable read. MSVC deprecates std::getenv (C4996) and release builds
// compile with -WX, so use _dupenv_s there. Returns std::nullopt when unset.
[[nodiscard]] inline std::optional<std::string> GetEnvOpt(const char* name) {
#ifdef _MSC_VER
  char* value = nullptr;
  size_t len = 0;
  const bool ok = _dupenv_s(&value, &len, name) == 0 && value != nullptr;
  std::optional<std::string> result = ok ? std::optional<std::string>(value) : std::nullopt;
  std::free(value);
  return result;
#else
  const char* value = std::getenv(name);
  return value != nullptr ? std::optional<std::string>(value) : std::nullopt;
#endif
}

// Returns the environment variable value, or an empty string when unset.
[[nodiscard]] inline std::string GetEnvVar(const char* name) { return GetEnvOpt(name).value_or(""); }

}  // namespace octarine
