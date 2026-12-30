#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

struct lua_State;

#if defined(__clang__) || defined(__GNUC__)
#define OCTARINE_FRAME_ALLOC_EXPORT __attribute__((visibility("default")))
#else
#define OCTARINE_FRAME_ALLOC_EXPORT
#endif

namespace octarine {

struct FrameAllocSample {
  std::uint64_t frameIndex = 0U;
  double frameMs = 0.0;
  std::uint64_t cppAllocs = 0U;
  std::uint64_t cppDeallocs = 0U;
  std::uint64_t cppBytes = 0U;
  std::uint64_t cppFreedBytes = 0U;
  std::uint64_t luaAllocs = 0U;
  std::uint64_t luaBytes = 0U;
  std::uint64_t luaFreedBytes = 0U;
  double luaHeapKb = 0.0;
};

struct FrameAllocSummary {
  std::uint64_t totalFrames = 0U;
  std::uint64_t warmupFramesSkipped = 0U;
  std::uint64_t steadyFrames = 0U;
  std::uint64_t totalCppAllocs = 0U;
  std::uint64_t totalCppDeallocs = 0U;
  std::uint64_t totalCppBytes = 0U;
  std::uint64_t totalCppFreedBytes = 0U;
  std::uint64_t totalLuaAllocs = 0U;
  std::uint64_t totalLuaBytes = 0U;
  std::uint64_t totalLuaFreedBytes = 0U;
  double avgCppAllocsPerFrame = 0.0;
  double avgCppBytesPerFrame = 0.0;
  double avgLuaAllocsPerFrame = 0.0;
  double avgLuaBytesPerFrame = 0.0;
  double peakLuaHeapKb = 0.0;
  std::uint64_t maxFrameTotalAllocs = 0U;
  std::uint64_t maxFrameTotalBytes = 0U;
};

#if defined(OCTARINE_ALLOC_TRACKING)

namespace detail {

struct FrameAllocHooks {
  void (*configureFromEnv)() = nullptr;
  void (*enable)(bool) noexcept = nullptr;
  bool (*isEnabled)() noexcept = nullptr;
  void (*setWarmupFrames)(std::uint64_t) noexcept = nullptr;
  void (*setOutputPath)(std::string_view) = nullptr;
  void (*reset)() noexcept = nullptr;
  void (*installLuaHook)(lua_State*) noexcept = nullptr;
  void (*uninstallLuaHook)(lua_State*) noexcept = nullptr;
  void (*beginFrame)(std::uint64_t) noexcept = nullptr;
  void (*endFrame)(double, lua_State*) noexcept = nullptr;
  FrameAllocSummary (*getSummary)() noexcept = nullptr;
  std::vector<FrameAllocSample> (*getTopSpikeFrames)() = nullptr;
  std::string (*formatSummary)() = nullptr;
  std::string (*toJsonString)() = nullptr;
  bool (*dumpJson)(std::string_view) = nullptr;
  void (*dumpOnShutdown)() = nullptr;
};

// Shared hook table populated by FrameAllocTracker.cpp when linked into an executable.
// Executables that link octarine_engine without FrameAllocTracker.cpp observe null hooks
// (clean no-ops), avoiding undefined symbols and global operator new ODR collisions.
[[nodiscard]] OCTARINE_FRAME_ALLOC_EXPORT inline FrameAllocHooks& MutableFrameAllocHooks() noexcept {
  static FrameAllocHooks hooks{};
  return hooks;
}

}  // namespace detail

class FrameAllocTracker {
 public:
  static constexpr std::size_t kTopSpikeCapacity = 20U;

  // Reads OCTARINE_ALLOC_TRACE=1, OCTARINE_ALLOC_TRACE_OUT=<path>, and OCTARINE_ALLOC_TRACE_WARMUP=<n>.
  static void ConfigureFromEnv() {
    if (const auto fn = detail::MutableFrameAllocHooks().configureFromEnv; fn != nullptr) {
      fn();
    }
  }

  static void Enable(const bool enabled) noexcept {
    if (const auto fn = detail::MutableFrameAllocHooks().enable; fn != nullptr) {
      fn(enabled);
    }
  }

  [[nodiscard]] static bool IsEnabled() noexcept {
    if (const auto fn = detail::MutableFrameAllocHooks().isEnabled; fn != nullptr) {
      return fn();
    }
    return false;
  }

  static void SetWarmupFrames(const std::uint64_t frames) noexcept {
    if (const auto fn = detail::MutableFrameAllocHooks().setWarmupFrames; fn != nullptr) {
      fn(frames);
    }
  }

  static void SetOutputPath(const std::string_view path) {
    if (const auto fn = detail::MutableFrameAllocHooks().setOutputPath; fn != nullptr) {
      fn(path);
    }
  }

  static void Reset() noexcept {
    if (const auto fn = detail::MutableFrameAllocHooks().reset; fn != nullptr) {
      fn();
    }
  }

  // Chain-safe lua_setallocf wrapper preserving the previous allocator so nested wrappers
  // (e.g. ScopedLuaAllocLimit in LuaTableSaveCodec.cpp) save and restore cleanly.
  static void InstallLuaHook(lua_State* lua) noexcept {
    if (const auto fn = detail::MutableFrameAllocHooks().installLuaHook; fn != nullptr) {
      fn(lua);
    }
  }

  static void UninstallLuaHook(lua_State* lua) noexcept {
    if (const auto fn = detail::MutableFrameAllocHooks().uninstallLuaHook; fn != nullptr) {
      fn(lua);
    }
  }

  static void BeginFrame(const std::uint64_t frameIndex) noexcept {
    if (const auto fn = detail::MutableFrameAllocHooks().beginFrame; fn != nullptr) {
      fn(frameIndex);
    }
  }

  static void EndFrame(const double frameMs, lua_State* lua = nullptr) noexcept {
    if (const auto fn = detail::MutableFrameAllocHooks().endFrame; fn != nullptr) {
      fn(frameMs, lua);
    }
  }

  [[nodiscard]] static FrameAllocSummary GetSummary() noexcept {
    if (const auto fn = detail::MutableFrameAllocHooks().getSummary; fn != nullptr) {
      return fn();
    }
    return FrameAllocSummary{};
  }

  [[nodiscard]] static std::vector<FrameAllocSample> GetTopSpikeFrames() {
    if (const auto fn = detail::MutableFrameAllocHooks().getTopSpikeFrames; fn != nullptr) {
      return fn();
    }
    return {};
  }

  [[nodiscard]] static std::string FormatSummary() {
    if (const auto fn = detail::MutableFrameAllocHooks().formatSummary; fn != nullptr) {
      return fn();
    }
    return {};
  }

  [[nodiscard]] static std::string ToJsonString() {
    if (const auto fn = detail::MutableFrameAllocHooks().toJsonString; fn != nullptr) {
      return fn();
    }
    return {};
  }

  static bool DumpJson(const std::string_view path) {
    if (const auto fn = detail::MutableFrameAllocHooks().dumpJson; fn != nullptr) {
      return fn(path);
    }
    return false;
  }

  static void DumpOnShutdown() {
    if (const auto fn = detail::MutableFrameAllocHooks().dumpOnShutdown; fn != nullptr) {
      fn();
    }
  }
};

#else  // !OCTARINE_ALLOC_TRACKING - zero-overhead no-op stubs (default, player-release, ship-release)

class FrameAllocTracker {
 public:
  static constexpr std::size_t kTopSpikeCapacity = 20U;

  static void ConfigureFromEnv() noexcept {}
  static void Enable(bool /*enabled*/) noexcept {}
  [[nodiscard]] static bool IsEnabled() noexcept { return false; }
  static void SetWarmupFrames(std::uint64_t /*frames*/) noexcept {}
  static void SetOutputPath(std::string_view /*path*/) noexcept {}
  static void Reset() noexcept {}
  static void InstallLuaHook(lua_State* /*lua*/) noexcept {}
  static void UninstallLuaHook(lua_State* /*lua*/) noexcept {}
  static void BeginFrame(std::uint64_t /*frameIndex*/) noexcept {}
  static void EndFrame(double /*frameMs*/, lua_State* /*lua*/ = nullptr) noexcept {}
  [[nodiscard]] static FrameAllocSummary GetSummary() noexcept { return FrameAllocSummary{}; }
  [[nodiscard]] static std::vector<FrameAllocSample> GetTopSpikeFrames() { return {}; }
  [[nodiscard]] static std::string FormatSummary() {
    std::string out;
    return out;
  }
  [[nodiscard]] static std::string ToJsonString() {
    std::string out;
    return out;
  }
  static bool DumpJson(std::string_view /*path*/) noexcept { return false; }
  static void DumpOnShutdown() noexcept {}
};

#endif

}  // namespace octarine
