#pragma once
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <source_location>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "General/Logger.h"
#include "General/TraceRecorder.h"

namespace PerfUtils {
template <typename Clock>
inline std::string DurationToMs(const std::chrono::time_point<Clock> start, const std::chrono::time_point<Clock> end) {
  const auto duration = std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
  const auto ms = static_cast<double>(duration) * 0.001;
  return std::to_string(ms);
}

// Returns the value at the given percentile (0..1) of `samples`, partitioning in-place.
inline float GetPercentileInPlace(std::vector<float>& samples, const float percentile) {
  assert(percentile >= 0 && percentile <= 1);
  if (samples.empty()) {
    return 0.0f;
  }
  const auto elementNum =
      std::min(static_cast<size_t>(static_cast<float>(samples.size()) * percentile), samples.size() - 1);
  std::ranges::nth_element(samples, samples.begin() + static_cast<std::ptrdiff_t>(elementNum));
  return samples[elementNum];
}

// Returns the value at the given percentile (0..1) of `samples`, or 0 if empty.
inline float GetPercentile(const std::vector<float>& samples, const float percentile) {
  if (samples.empty()) {
    return 0.0f;
  }
  std::vector<float> scratchpad(samples);
  return GetPercentileInPlace(scratchpad, percentile);
}

class ScopedTimer {
 public:
  explicit ScopedTimer(const char* name, const char* category = "profile",
                       const std::source_location& loc = std::source_location::current())
      : m_staticName(name),
        m_category(category != nullptr ? category : "profile"),
        m_location(loc),
        m_start(std::chrono::steady_clock::now()) {}

  explicit ScopedTimer(std::string name, const char* category = "profile",
                       const std::source_location& loc = std::source_location::current())
      : m_category(category != nullptr ? category : "profile"),
        m_ownedName(std::move(name)),
        m_location(loc),
        m_start(std::chrono::steady_clock::now()) {}

  explicit ScopedTimer(const std::source_location& loc = std::source_location::current())
      : m_location(loc), m_start(std::chrono::steady_clock::now()) {}

  ScopedTimer(const ScopedTimer&) = delete;
  ScopedTimer& operator=(const ScopedTimer&) = delete;

  ScopedTimer(ScopedTimer&&) = delete;
  ScopedTimer& operator=(ScopedTimer&&) = delete;

  ~ScopedTimer() {
    try {
      const auto end = std::chrono::steady_clock::now();
      const char* resolvedName = m_staticName;
      if (resolvedName == nullptr) {
        resolvedName = m_ownedName.empty() ? m_location.function_name() : m_ownedName.c_str();
      } else if (resolvedName[0] == '\0') {
        resolvedName = m_location.function_name();
      }
#ifdef OCTARINE_PROFILING
      if (octarine::TraceRecorder::IsActive()) {
        const auto startNs = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(m_start.time_since_epoch()).count());
        const auto durNs =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - m_start).count());
        octarine::TraceRecorder::RecordComplete(resolvedName, m_category, startNs, durNs);
        return;
      }
#endif
      Logger::Info(std::string("TIMER: ") + resolvedName + ": " + DurationToMs(m_start, end) + "ms");
    } catch (const std::exception& e) {
      std::fprintf(stderr, "PerfUtils::ScopedTimer destructor error: %s\n", e.what());
    } catch (...) {
      std::fputs("PerfUtils::ScopedTimer destructor unknown error\n", stderr);
    }
  }

 private:
  const char* m_staticName{nullptr};
  [[maybe_unused]] const char* m_category{"profile"};
  std::string m_ownedName;
  std::source_location m_location;
  std::chrono::time_point<std::chrono::steady_clock> m_start;
};

// Thread-local duration accumulator. Keeping state thread_local eliminates cross-thread
// Reset() races between background workers (e.g., async collision) and the main thread.
class ProfilingAccumulator {
 public:
  struct ThreadState {
    std::chrono::steady_clock::rep startTicks{0};
    std::map<std::string, long long> accumulatedTimes;
  };

  static void Add(const std::string& timerName, const long long duration_microseconds) {
    CurrentThreadState().accumulatedTimes[timerName] += duration_microseconds;
  }

  static void Reset() {
    auto& state = CurrentThreadState();
    state.accumulatedTimes.clear();
    state.startTicks = std::chrono::steady_clock::now().time_since_epoch().count();
  }

  static void Report(const std::string& reportName) {
    const auto& state = CurrentThreadState();
    const auto start = std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(state.startTicks));
    const auto end = std::chrono::steady_clock::now();
#ifdef OCTARINE_PROFILING
    if (octarine::TraceRecorder::IsActive()) {
      const auto startNs = static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count());
      const auto durNs =
          static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
      octarine::TraceRecorder::RecordComplete(reportName.c_str(), "accum", startNs, durNs);
      return;
    }
#endif
    const std::string header = "--- Accumulated Performance Report: " + reportName + " ---";
    Logger::Info(header);
    Logger::Info("ACCUM TOTAL: " + DurationToMs(start, end) + "ms");
    for (const auto& [name, total_duration] : state.accumulatedTimes) {
      const auto ms = static_cast<double>(total_duration) * 0.001;
      Logger::Info("ACCUM: " + name + ": " + std::to_string(ms) + "ms");
    }
    Logger::Info(std::string(header.size(), '-'));
  }

  static std::map<std::string, long long> GetAccumulatedTimes() { return CurrentThreadState().accumulatedTimes; }

  static void Clear() { CurrentThreadState().accumulatedTimes.clear(); }

  // Swaps out the calling thread's current state and begins a clean nested session.
  static ThreadState SwapAndResetForSession() {
    auto& state = CurrentThreadState();
    ThreadState fresh;
    fresh.startTicks = std::chrono::steady_clock::now().time_since_epoch().count();
    std::swap(state, fresh);
    return fresh;
  }

  static void RestoreSessionState(ThreadState previous) { CurrentThreadState() = std::move(previous); }

 private:
  static ThreadState& CurrentThreadState() {
    thread_local ThreadState state;
    return state;
  }
};

class AccumulatingScopedTimer {
 public:
  explicit AccumulatingScopedTimer(std::string name)
      : m_name(std::move(name)), m_start(std::chrono::steady_clock::now()) {}

  ~AccumulatingScopedTimer() {
    try {
      const auto end = std::chrono::steady_clock::now();
      const auto duration = std::chrono::duration_cast<std::chrono::microseconds>(end - m_start).count();
      ProfilingAccumulator::Add(m_name, duration);
    } catch (const std::exception& e) {
      std::fprintf(stderr, "PerfUtils::AccumulatingScopedTimer destructor error: %s\n", e.what());
    } catch (...) {
      std::fputs("PerfUtils::AccumulatingScopedTimer destructor unknown error\n", stderr);
    }
  }

  AccumulatingScopedTimer(const AccumulatingScopedTimer&) = delete;
  AccumulatingScopedTimer& operator=(const AccumulatingScopedTimer&) = delete;
  AccumulatingScopedTimer(AccumulatingScopedTimer&&) = delete;
  AccumulatingScopedTimer& operator=(AccumulatingScopedTimer&&) = delete;

 private:
  std::string m_name;
  std::chrono::time_point<std::chrono::steady_clock> m_start;
};

class AggregateProfilingSession {
 public:
  explicit AggregateProfilingSession(std::string name)
      : m_name(std::move(name)), m_previousState(ProfilingAccumulator::SwapAndResetForSession()) {}

  ~AggregateProfilingSession() {
    try {
      ProfilingAccumulator::Report(m_name);
    } catch (const std::exception& e) {
      std::fprintf(stderr, "PerfUtils::AggregateProfilingSession destructor error: %s\n", e.what());
    } catch (...) {
      std::fputs("PerfUtils::AggregateProfilingSession destructor unknown error\n", stderr);
    }
    try {
      ProfilingAccumulator::RestoreSessionState(std::move(m_previousState));
    } catch (...) {
      std::fputs("PerfUtils::AggregateProfilingSession restore error\n", stderr);
    }
  }

  AggregateProfilingSession(const AggregateProfilingSession&) = delete;
  AggregateProfilingSession& operator=(const AggregateProfilingSession&) = delete;
  AggregateProfilingSession(AggregateProfilingSession&&) = delete;
  AggregateProfilingSession& operator=(AggregateProfilingSession&&) = delete;

 private:
  std::string m_name;
  ProfilingAccumulator::ThreadState m_previousState;
};

// Frame-scoped integer counters, separate from duration-based profiling.
// Counters support atomic accumulation (Add) or single-writer snapshots (Set).
// ResetValues() clears values per frame while preserving allocations, allowing
// callers to cache counter pointers across frames.
class PerfCounters {
 public:
  static std::atomic<long long>* GetOrCreate(const std::string& name) {
    {
      std::scoped_lock lock(s_mutex);
      if (const auto it = s_counters.find(name); it != s_counters.end()) {
        return it->second.get();
      }
      auto slot = std::make_unique<std::atomic<long long>>(0);
      auto* raw = slot.get();
      s_counters.emplace(name, std::move(slot));
      return raw;
    }
  }

  static void Add(const std::string& name, const long long delta = 1) {
    GetOrCreate(name)->fetch_add(delta, std::memory_order_relaxed);
  }

  static void Set(const std::string& name, const long long value) {
    GetOrCreate(name)->store(value, std::memory_order_relaxed);
  }

  // Zero every registered counter without destroying the slots. Called once per frame so
  // accumulated values are per-frame, while pointer handles cached by hot-path callers stay
  // valid across frames.
  static void ResetValues() {
    std::scoped_lock lock(s_mutex);
    for (const auto& [name, counter] : s_counters) {
      counter->store(0, std::memory_order_relaxed);
    }
  }

  static void Clear() {
    std::scoped_lock lock(s_mutex);
    s_counters.clear();
  }

  static std::map<std::string, long long> GetCounters() {
    std::scoped_lock lock(s_mutex);
    std::map<std::string, long long> result;
    for (const auto& [name, counter] : s_counters) {
      result[name] = counter->load(std::memory_order_relaxed);
    }
    return result;
  }

  // Emit each counter as `COUNTER: name: value` on the logger, or as binary trace counter
  // events when TraceRecorder is active (avoiding spdlog I/O distortion during trace captures).
  static void Report() {
    std::scoped_lock lock(s_mutex);
#ifdef OCTARINE_PROFILING
    if (octarine::TraceRecorder::IsActive()) {
      const std::uint64_t tsNs = octarine::TraceRecorder::NowNs();
      for (const auto& [name, counter] : s_counters) {
        octarine::TraceRecorder::RecordCounter(name.c_str(), "counter", tsNs,
                                               static_cast<std::int64_t>(counter->load(std::memory_order_relaxed)));
      }
      return;
    }
#endif
    for (const auto& [name, counter] : s_counters) {
      Logger::Info("COUNTER: " + name + ": " + std::to_string(counter->load(std::memory_order_relaxed)));
    }
  }

 private:
  inline static std::mutex s_mutex;
  inline static std::map<std::string, std::unique_ptr<std::atomic<long long>>> s_counters;
};

template <typename Func>
auto LogTime(const std::string& name, Func&& func) -> std::invoke_result_t<Func> {
  const auto start = std::chrono::steady_clock::now();
  if constexpr (std::is_void_v<std::invoke_result_t<Func>>) {
    std::forward<Func>(func)();
    const auto end = std::chrono::steady_clock::now();
#ifdef OCTARINE_PROFILING
    if (octarine::TraceRecorder::IsActive()) {
      const auto startNs = static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count());
      const auto durNs =
          static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
      octarine::TraceRecorder::RecordComplete(name.c_str(), "profile", startNs, durNs);
      return;
    }
#endif
    Logger::Info("TIMER: " + name + ": " + DurationToMs(start, end) + "ms");
    return;
  } else {
    auto result = std::forward<Func>(func)();
    const auto end = std::chrono::steady_clock::now();
#ifdef OCTARINE_PROFILING
    if (octarine::TraceRecorder::IsActive()) {
      const auto startNs = static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count());
      const auto durNs =
          static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
      octarine::TraceRecorder::RecordComplete(name.c_str(), "profile", startNs, durNs);
      return result;
    }
#endif
    Logger::Info("TIMER: " + name + ": " + DurationToMs(start, end) + "ms");
    return result;
  }
}
}  // namespace PerfUtils

// When OCTARINE_PROFILING is defined (via CMake), these macros create scoped timers
// that log system-level frame timing (or record binary events into TraceRecorder when active).
// When NOT defined, they compile to nothing.
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- two-level token pasting required for __LINE__ guard names
#define OCT_CONCAT_INNER(a, b) a##b
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- two-level token pasting required for __LINE__ guard names
#define OCT_CONCAT(a, b) OCT_CONCAT_INNER(a, b)
#ifdef OCTARINE_PROFILING
#define PROFILE_SCOPE PerfUtils::ScopedTimer OCT_CONCAT(timer_, __LINE__)(__FUNCTION__)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- declares __LINE__-scoped RAII timer at call site
#define PROFILE_NAMED_SCOPE(name) PerfUtils::ScopedTimer OCT_CONCAT(timer_, __LINE__)(name)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- declares __LINE__-scoped RAII timer at call site
#define ACCUMULATE_PROFILE_SCOPE(name) PerfUtils::AccumulatingScopedTimer OCT_CONCAT(accTimer_, __LINE__)(name)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- declares __LINE__-scoped RAII session at call site
#define AGGREGATE_PROFILE_SESSION(name) PerfUtils::AggregateProfilingSession OCT_CONCAT(aggSession_, __LINE__)(name)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time toggleable profiling hook stripped when disabled
#define PROFILE_COUNTER_ADD(name, delta) PerfUtils::PerfCounters::Add((name), (delta))
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time toggleable profiling hook stripped when disabled
#define PROFILE_COUNTER_SET(name, value) PerfUtils::PerfCounters::Set((name), (value))
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time toggleable profiling hook stripped when disabled
#define PROFILE_COUNTER_HANDLE(name) PerfUtils::PerfCounters::GetOrCreate(name)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time toggleable profiling hook stripped when disabled
#define PROFILE_COUNTER_INC(handle)                                                             \
  do {                                                                                          \
    if (auto* counterHandle = (handle)) counterHandle->fetch_add(1, std::memory_order_relaxed); \
  } while (0)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time toggleable profiling hook stripped when disabled
#define PROFILE_COUNTERS_REPORT() PerfUtils::PerfCounters::Report()
#else
#define PROFILE_SCOPE ((void)0)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time disabled RAII scope-guard macro
#define PROFILE_NAMED_SCOPE(name) ((void)0)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time disabled RAII scope-guard macro
#define ACCUMULATE_PROFILE_SCOPE(name) ((void)0)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time disabled RAII scope-guard macro
#define AGGREGATE_PROFILE_SESSION(name) ((void)0)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time disabled profiling hook avoiding argument evaluation
#define PROFILE_COUNTER_ADD(name, delta) ((void)0)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time disabled profiling hook avoiding argument evaluation
#define PROFILE_COUNTER_SET(name, value) ((void)0)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time disabled profiling hook avoiding argument evaluation
#define PROFILE_COUNTER_HANDLE(name) (nullptr)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time disabled profiling hook avoiding argument evaluation
#define PROFILE_COUNTER_INC(handle) ((void)0)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) -- compile-time disabled profiling hook avoiding argument evaluation
#define PROFILE_COUNTERS_REPORT() ((void)0)
#endif
