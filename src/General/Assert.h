// SPDX-FileCopyrightText: 2026 Octarine Club
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdio>
#include <cstdlib>

namespace octarine::detail {

[[noreturn]] inline void VerifyFailed(const char* expr, const char* msg, const char* file, const int line) noexcept {
  std::fprintf(stderr, "[OCT_VERIFY FAILED] %s:%d: (%s) - %s\n", file, line, expr, msg != nullptr ? msg : "");
  std::fflush(stderr);
  std::abort();
}

inline void VerifyCheck(const bool ok, const char* expr, const char* msg, const char* file, const int line) noexcept {
  if (!ok) [[unlikely]] {
    VerifyFailed(expr, msg, file, line);
  }
}

}  // namespace octarine::detail

// Always-on fail-fast invariant check for cold boundary paths (chunk allocation, pak/asset
// loading, deserialization, config preconditions). Do NOT use inside hot ECS iteration or
// per-particle update loops.
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define OCT_VERIFY(cond, msg) ::octarine::detail::VerifyCheck(static_cast<bool>(cond), #cond, (msg), __FILE__, __LINE__)
