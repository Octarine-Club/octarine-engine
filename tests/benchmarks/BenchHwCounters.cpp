#include "BenchHwCounters.h"

#include <atomic>

#if defined(__APPLE__)
#include <libproc.h>
#include <unistd.h>

namespace {
bench::HwSnapshot PlatformSampleHw() {
  bench::HwSnapshot s{};
  rusage_info_v4 ri{};
  if (proc_pid_rusage(getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&ri)) == 0) {
    s.instructions = ri.ri_instructions;
    s.cycles = ri.ri_cycles;
    s.instructionsSample = {ri.ri_instructions, 0, 0, true};
    s.cyclesSample = {ri.ri_cycles, 0, 0, true};
    s.valid = true;
  }
  return s;
}
}  // namespace
#elif defined(__linux__)
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace {

enum EventSlot : std::uint8_t {
  kInstructions = 0,
  kCycles = 1,
  kBranchMisses = 2,
  kLlcMisses = 3,
  kL1dMisses = 4,
  kEventCount = 5,
};

struct EventSpec {
  uint32_t type = 0;
  uint64_t config = 0;
};

constexpr std::array<EventSpec, kEventCount> kEventSpecs = {{
    {PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS},
    {PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES},
    {PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES},
    {PERF_TYPE_HARDWARE, PERF_COUNT_HW_CACHE_MISSES},
    {PERF_TYPE_HW_CACHE, static_cast<uint64_t>(PERF_COUNT_HW_CACHE_L1D) |
                             (static_cast<uint64_t>(PERF_COUNT_HW_CACHE_OP_READ) << 8U) |
                             (static_cast<uint64_t>(PERF_COUNT_HW_CACHE_RESULT_MISS) << 16U)},
}};

constexpr uint64_t kGroupReadFormat =
    PERF_FORMAT_GROUP | PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
constexpr uint64_t kSingleReadFormat = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;

long PerfEventOpen(struct perf_event_attr* hwEvent, pid_t pid, int cpu, int groupFd, unsigned long flags) {
  return syscall(__NR_perf_event_open, hwEvent, pid, cpu, groupFd, flags);
}

struct GroupReadBuffer {
  uint64_t nr = 0;
  uint64_t timeEnabled = 0;
  uint64_t timeRunning = 0;
  uint64_t values[kEventCount]{};
};

struct SingleReadBuffer {
  uint64_t value = 0;
  uint64_t timeEnabled = 0;
  uint64_t timeRunning = 0;
};

class LinuxPmuReader {
 public:
  LinuxPmuReader() { Initialize(); }

  ~LinuxPmuReader() { CloseAll(); }

  LinuxPmuReader(const LinuxPmuReader&) = delete;
  LinuxPmuReader& operator=(const LinuxPmuReader&) = delete;

  [[nodiscard]] bench::HwSnapshot Sample() const {
    if (grouped_) {
      return SampleGrouped();
    }
    return SampleUngrouped();
  }

 private:
  void CloseAll() {
    for (int& fd : fds_) {
      if (fd >= 0) {
        close(fd);
        fd = -1;
      }
    }
    groupPos_.fill(-1);
    groupSize_ = 0;
    grouped_ = false;
  }

  static struct perf_event_attr MakeAttr(const EventSpec& spec, const uint64_t readFormat, const bool disabled,
                                         const bool inherit) {
    struct perf_event_attr pe {};
    pe.size = sizeof(struct perf_event_attr);
    pe.type = spec.type;
    pe.config = spec.config;
    pe.disabled = disabled ? 1U : 0U;
    pe.exclude_kernel = 1U;
    pe.exclude_hv = 1U;
    pe.inherit = inherit ? 1U : 0U;
    pe.read_format = readFormat;
    return pe;
  }

  bool TryOpenGrouped() {
    CloseAll();
    // Linux rejects PERF_FORMAT_GROUP when inherit=1; grouped reads must set inherit=0 and
    // therefore measure only the calling thread (excluding ThreadPool workers on parallel
    // benchmarks, unlike macOS proc_pid_rusage which is process-wide).
    auto leaderAttr = MakeAttr(kEventSpecs[kInstructions], kGroupReadFormat, /*disabled=*/true, /*inherit=*/false);
    const auto leaderFd = static_cast<int>(PerfEventOpen(&leaderAttr, 0, -1, -1, 0));
    if (leaderFd < 0) {
      return false;
    }
    fds_[kInstructions] = leaderFd;
    groupPos_[kInstructions] = 0;
    groupSize_ = 1;

    for (std::size_t i = kCycles; i < kEventCount; ++i) {
      auto siblingAttr = MakeAttr(kEventSpecs[i], kGroupReadFormat, /*disabled=*/false, /*inherit=*/false);
      const auto fd = static_cast<int>(PerfEventOpen(&siblingAttr, 0, -1, leaderFd, 0));
      if (fd >= 0) {
        fds_[i] = fd;
        groupPos_[i] = static_cast<int>(groupSize_);
        ++groupSize_;
      }
    }

    if (fds_[kCycles] < 0) {
      CloseAll();
      return false;
    }

    static_cast<void>(ioctl(leaderFd, PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP));
    static_cast<void>(ioctl(leaderFd, PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP));
    grouped_ = true;

    // Probe that the group actually co-schedules on hardware counters (some VMs/CPUs have fewer
    // generic PMU registers than events, which yields timeRunning == 0 for an oversized group).
    uint64_t probeSink = 0;
    for (uint64_t i = 0; i < 4096U; ++i) {
      probeSink += i;
    }
    benchmark::DoNotOptimize(probeSink);

    const bench::HwSnapshot probe = SampleGrouped();
    if (!probe.valid || probe.instructionsSample.timeRunning == 0 || probe.instructionsSample.value == 0) {
      CloseAll();
      return false;
    }
    return true;
  }

  void OpenUngrouped() {
    CloseAll();
    for (std::size_t i = 0; i < kEventCount; ++i) {
      auto attr = MakeAttr(kEventSpecs[i], kSingleReadFormat, /*disabled=*/false, /*inherit=*/true);
      fds_[i] = static_cast<int>(PerfEventOpen(&attr, 0, -1, -1, 0));
    }
    grouped_ = false;
  }

  void Initialize() {
    if (!TryOpenGrouped()) {
      OpenUngrouped();
    }
  }

  [[nodiscard]] bench::HwSnapshot SampleGrouped() const {
    bench::HwSnapshot s{};
    const int leaderFd = fds_[kInstructions];
    if (leaderFd < 0 || groupSize_ == 0 || groupSize_ > kEventCount) {
      return s;
    }

    GroupReadBuffer buf{};
    const std::size_t expectedBytes = (3U + groupSize_) * sizeof(uint64_t);
    const ssize_t got = read(leaderFd, &buf, expectedBytes);
    if (got != static_cast<ssize_t>(expectedBytes) || buf.nr != groupSize_) {
      return s;
    }

    const auto readSlot = [&](const EventSlot slot) -> bench::HwCounterSample {
      const int pos = groupPos_[slot];
      if (pos < 0 || static_cast<std::size_t>(pos) >= buf.nr) {
        return bench::HwCounterSample{};
      }
      return bench::HwCounterSample{buf.values[pos], buf.timeEnabled, buf.timeRunning, true};
    };

    s.instructionsSample = readSlot(kInstructions);
    s.cyclesSample = readSlot(kCycles);
    s.branchMisses = readSlot(kBranchMisses);
    s.llcMisses = readSlot(kLlcMisses);
    s.l1dMisses = readSlot(kL1dMisses);
    s.instructions = s.instructionsSample.value;
    s.cycles = s.cyclesSample.value;
    s.valid = s.instructionsSample.valid && s.cyclesSample.valid;
    return s;
  }

  [[nodiscard]] bench::HwSnapshot SampleUngrouped() const {
    bench::HwSnapshot s{};
    const auto readSingle = [&](const EventSlot slot) -> bench::HwCounterSample {
      const int fd = fds_[slot];
      if (fd < 0) {
        return bench::HwCounterSample{};
      }
      SingleReadBuffer buf{};
      if (read(fd, &buf, sizeof(buf)) != static_cast<ssize_t>(sizeof(buf))) {
        return bench::HwCounterSample{};
      }
      return bench::HwCounterSample{buf.value, buf.timeEnabled, buf.timeRunning, true};
    };

    s.instructionsSample = readSingle(kInstructions);
    s.cyclesSample = readSingle(kCycles);
    s.branchMisses = readSingle(kBranchMisses);
    s.llcMisses = readSingle(kLlcMisses);
    s.l1dMisses = readSingle(kL1dMisses);
    s.instructions = s.instructionsSample.value;
    s.cycles = s.cyclesSample.value;
    s.valid = s.instructionsSample.valid && s.cyclesSample.valid;
    return s;
  }

  std::array<int, kEventCount> fds_{-1, -1, -1, -1, -1};
  std::array<int, kEventCount> groupPos_{-1, -1, -1, -1, -1};
  std::size_t groupSize_ = 0;
  bool grouped_ = false;
};

bench::HwSnapshot PlatformSampleHw() {
  static LinuxPmuReader reader{};
  return reader.Sample();
}

}  // namespace
#else
namespace {
bench::HwSnapshot PlatformSampleHw() { return bench::HwSnapshot{}; }
}  // namespace
#endif

namespace bench {

namespace {

std::atomic<bool>& HwCountersEnabledFlag() noexcept {
  static std::atomic<bool> enabled{false};
  return enabled;
}

bool ComputeScaledDelta(const HwCounterSample& start, const HwCounterSample& end, double& outDelta) noexcept {
  if (!start.valid || !end.valid) {
    return false;
  }
  const uint64_t rawDelta = end.value >= start.value ? (end.value - start.value) : 0U;
  if (end.timeEnabled > start.timeEnabled) {
    const uint64_t deltaEnabled = end.timeEnabled - start.timeEnabled;
    const uint64_t deltaRunning = end.timeRunning >= start.timeRunning ? (end.timeRunning - start.timeRunning) : 0U;
    if (deltaRunning == 0U) {
      return false;
    }
    if (deltaEnabled > deltaRunning) {
      outDelta =
          static_cast<double>(rawDelta) * (static_cast<double>(deltaEnabled) / static_cast<double>(deltaRunning));
      return true;
    }
  }
  outDelta = static_cast<double>(rawDelta);
  return true;
}

}  // namespace

void SetHwCountersEnabled(const bool enabled) noexcept {
  HwCountersEnabledFlag().store(enabled, std::memory_order_relaxed);
#if defined(__linux__)
  // Initialize LinuxPmuReader eagerly before benchmarks spawn ThreadPool workers so the
  // ungrouped inherit=1 fallback captures worker threads created after startup.
  if (enabled) {
    static_cast<void>(PlatformSampleHw());
  }
#endif
}

bool AreHwCountersEnabled() noexcept { return HwCountersEnabledFlag().load(std::memory_order_relaxed); }

HwCounterScope::HwCounterScope(const double entitiesPerIteration) : entitiesPerIteration_(entitiesPerIteration) {
  if (AreHwCountersEnabled()) {
    startSnapshot_ = PlatformSampleHw();
  }
}

HwCounterScope::~HwCounterScope() {
  if (!stopped_) {
    Stop();
  }
}

void HwCounterScope::Stop() {
  if (stopped_) return;
  if (AreHwCountersEnabled() && startSnapshot_.valid) {
    endSnapshot_ = PlatformSampleHw();
  }
  stopped_ = true;
}

void HwCounterScope::Report(benchmark::State& state) const {
  if (!AreHwCountersEnabled() || !startSnapshot_.valid || !endSnapshot_.valid) return;
  const auto iters = static_cast<double>(state.iterations());
  if (iters <= 0.0) return;

  double instDelta = 0.0;
  double cycleDelta = 0.0;
  if (!ComputeScaledDelta(startSnapshot_.instructionsSample, endSnapshot_.instructionsSample, instDelta) ||
      !ComputeScaledDelta(startSnapshot_.cyclesSample, endSnapshot_.cyclesSample, cycleDelta)) {
    return;
  }

  state.counters["inst_per_iter"] = instDelta / iters;
  if (cycleDelta > 0.0) {
    state.counters["ipc"] = instDelta / cycleDelta;
  }
  if (entitiesPerIteration_ > 0.0) {
    const double totalEntities = iters * entitiesPerIteration_;
    state.counters["inst_per_entity"] = instDelta / totalEntities;
    state.counters["cycles_per_entity"] = cycleDelta / totalEntities;
  } else {
    state.counters["cycles_per_iter"] = cycleDelta / iters;
  }

  const auto emitMissCounter = [&](const HwCounterSample& startSample, const HwCounterSample& endSample,
                                   const char* perEntityKey, const char* perIterKey) {
    double missDelta = 0.0;
    if (!ComputeScaledDelta(startSample, endSample, missDelta)) {
      return;
    }
    if (entitiesPerIteration_ > 0.0) {
      state.counters[perEntityKey] = missDelta / (iters * entitiesPerIteration_);
    } else {
      state.counters[perIterKey] = missDelta / iters;
    }
  };

  emitMissCounter(startSnapshot_.l1dMisses, endSnapshot_.l1dMisses, "l1d_miss_per_entity", "l1d_miss_per_iter");
  emitMissCounter(startSnapshot_.llcMisses, endSnapshot_.llcMisses, "llc_miss_per_entity", "llc_miss_per_iter");
  emitMissCounter(startSnapshot_.branchMisses, endSnapshot_.branchMisses, "branch_miss_per_entity",
                  "branch_miss_per_iter");
}

}  // namespace bench
