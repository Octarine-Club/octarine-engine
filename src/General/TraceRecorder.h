#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace octarine {

#ifdef OCTARINE_PROFILING
// Fixed-size binary trace record stored in thread-local ring buffers.
// Inline char arrays avoid heap allocations on the hot path and guarantee
// string lifetimes survive dynamic scope destruction and thread exit.
struct TraceEvent {
  static constexpr std::size_t kMaxCatLen = 19;
  static constexpr std::size_t kMaxNameLen = 78;

  std::uint64_t tsNs{0};
  std::uint64_t durNs{0};
  std::int64_t counterVal{0};
  std::uint32_t tid{0};
  char ph{'X'};
  std::array<char, kMaxCatLen + 1> cat{};
  std::array<char, kMaxNameLen + 1> name{};
};
static_assert(sizeof(TraceEvent) == 128, "TraceEvent must remain 128 bytes with no hidden padding");
#endif

// Lock-free per-thread ring buffer recorder emitting Chrome Trace / Perfetto JSON.
// Compiles out completely to zero-overhead inline stubs when OCTARINE_PROFILING is undefined.
class TraceRecorder {
 public:
  static constexpr std::size_t kDefaultRingCapacity = 65536;

#ifdef OCTARINE_PROFILING
  static void BeginSession(std::size_t ringCapacityPerThread = kDefaultRingCapacity);
  static void EndSession();
  static void Reset();

  [[nodiscard]] static bool IsActive() noexcept;
  [[nodiscard]] static std::uint64_t NowNs() noexcept;
  [[nodiscard]] static std::uint32_t CurrentThreadId();
  static void SetThreadName(const char* name);

  // Lock-free, zero-heap-allocation hot-path recording (after one-time per-thread slot setup).
  static void RecordComplete(const char* name, const char* cat, std::uint64_t tsNs, std::uint64_t durNs,
                             std::uint32_t tid = 0) noexcept;
  static void RecordCounter(const char* name, const char* cat, std::uint64_t tsNs, std::int64_t counterVal,
                            std::uint32_t tid = 0) noexcept;
  static void RecordEvent(const char* name, const char* cat, std::uint64_t tsNs, std::uint64_t durNs, std::uint32_t tid,
                          char ph, std::int64_t counterVal) noexcept;

  // Writes valid Chrome Trace / Perfetto JSON ({"displayTimeUnit":"ms","traceEvents":[...]}).
  [[nodiscard]] static bool DumpJson(const std::string& path);

  // Returns total events currently held across retired and active thread buffers.
  [[nodiscard]] static std::size_t BufferedEventCount();
#else
  static void BeginSession(std::size_t /*ringCapacityPerThread*/ = kDefaultRingCapacity) noexcept {}
  static void EndSession() noexcept {}
  static void Reset() noexcept {}

  [[nodiscard]] static constexpr bool IsActive() noexcept { return false; }
  [[nodiscard]] static constexpr std::uint64_t NowNs() noexcept { return 0; }
  [[nodiscard]] static constexpr std::uint32_t CurrentThreadId() noexcept { return 0; }
  static void SetThreadName(const char* /*name*/) noexcept {}

  static void RecordComplete(const char* /*name*/, const char* /*cat*/, std::uint64_t /*tsNs*/, std::uint64_t /*durNs*/,
                             std::uint32_t /*tid*/ = 0) noexcept {}
  static void RecordCounter(const char* /*name*/, const char* /*cat*/, std::uint64_t /*tsNs*/,
                            std::int64_t /*counterVal*/, std::uint32_t /*tid*/ = 0) noexcept {}
  static void RecordEvent(const char* /*name*/, const char* /*cat*/, std::uint64_t /*tsNs*/, std::uint64_t /*durNs*/,
                          std::uint32_t /*tid*/, char /*ph*/, std::int64_t /*counterVal*/) noexcept {}

  [[nodiscard]] static inline bool DumpJson(const std::string& /*path*/) noexcept { return false; }
  [[nodiscard]] static constexpr std::size_t BufferedEventCount() noexcept { return 0; }
#endif
};

}  // namespace octarine

#ifdef OCTARINE_PROFILING
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time toggleable tracing hook stripped when disabled
#define OCT_TRACE_BEGIN_SESSION(...) ::octarine::TraceRecorder::BeginSession(__VA_ARGS__)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time toggleable tracing hook stripped when disabled
#define OCT_TRACE_END_SESSION() ::octarine::TraceRecorder::EndSession()
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time toggleable tracing hook stripped when disabled
#define OCT_TRACE_DUMP_JSON(path) ::octarine::TraceRecorder::DumpJson(path)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time toggleable tracing hook stripped when disabled
#define OCT_TRACE_SET_THREAD_NAME(name) ::octarine::TraceRecorder::SetThreadName(name)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time toggleable tracing hook stripped when disabled
#define OCT_TRACE_COUNTER(name, val) \
  ::octarine::TraceRecorder::RecordCounter((name), "counter", ::octarine::TraceRecorder::NowNs(), (val))
#else
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time disabled tracing hook avoiding argument evaluation
#define OCT_TRACE_BEGIN_SESSION(...) ((void)0)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time disabled tracing hook avoiding argument evaluation
#define OCT_TRACE_END_SESSION() ((void)0)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time disabled tracing hook avoiding argument evaluation
#define OCT_TRACE_DUMP_JSON(path) (false)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time disabled tracing hook avoiding argument evaluation
#define OCT_TRACE_SET_THREAD_NAME(name) ((void)0)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time disabled tracing hook avoiding argument evaluation
#define OCT_TRACE_COUNTER(name, val) ((void)0)
#endif
