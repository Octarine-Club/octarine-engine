#pragma once

#include <cstdint>
#include <limits>
#include <random>

// Process-wide simulation RNG for engine systems that need randomness affecting gameplay state
// (e.g. deterministic spawning or repositioning). Seeded from std::random_device by default;
// call Seed() (Lua: set_sim_seed) to make runs reproducible for deterministic bot simulations.
// Not thread-safe: only call from systems that run on the main simulation thread.
namespace sim_random {

inline std::mt19937& Engine() {
  static std::mt19937 engine{std::random_device{}()};
  return engine;
}

inline void Seed(const uint32_t seed) { Engine().seed(seed); }

// Portable 32-bit raw draw. Narrowed explicitly to uint32_t because std::mt19937::result_type is
// uint_fast32_t (64-bit on glibc x86-64, 32-bit on macOS/Windows), while mt19937 only emits 32-bit words.
inline uint32_t NextU32() { return static_cast<uint32_t>(Engine()()); }

// Portable IEEE-754 [0.0F, 1.0F) draw derived from the top 24 bits of NextU32().
// Avoids std::uniform_real_distribution, whose implementation diverges across libstdc++, libc++, and MSVC STL.
inline float Float01() {
  constexpr int kDigits = std::numeric_limits<decltype(NextU32())>::digits;
  static_assert(kDigits >= 24, "SimRandom generator width must be at least 24 bits");
  constexpr unsigned int kShift = static_cast<unsigned int>(kDigits - 24);
  constexpr float kInvTwoTo24 = 1.0F / 16777216.0F;
  return static_cast<float>(NextU32() >> kShift) * kInvTwoTo24;
}

inline float RangeFloat(const float min, const float max) { return min + (Float01() * (max - min)); }

}  // namespace sim_random
