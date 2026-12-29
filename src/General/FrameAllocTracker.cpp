#include "General/FrameAllocTracker.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
#include <lua.hpp>
#include <new>
#include <sstream>
#include <string>

#include "General/EnvVar.h"
#include "General/Logger.h"
#include "General/Utf8Path.h"

#if defined(__APPLE__)
#include <malloc/malloc.h>
#elif defined(_WIN32)
#include <malloc.h>
#elif defined(__linux__)
#include <malloc.h>
#endif

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define OCTARINE_HAS_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#define OCTARINE_HAS_SANITIZER 1
#endif
#endif

namespace {

constexpr std::size_t kMaxTrackedThreads = 128U;
constexpr std::size_t kTopSpikeCap = octarine::FrameAllocTracker::kTopSpikeCapacity;
constexpr double kBytesPerKiB = 1024.0;

#if !defined(OCTARINE_HAS_SANITIZER)
[[nodiscard]] std::size_t PlatformAllocSize(void* ptr) noexcept {
  if (ptr == nullptr) {
    return 0U;
  }
#if defined(__APPLE__)
  return malloc_size(ptr);
#elif defined(_WIN32)
  return _msize(ptr);
#elif defined(__linux__)
  return malloc_usable_size(ptr);
#else
  return 0U;
#endif
}

[[nodiscard]] std::size_t PlatformAlignedAllocSize(void* ptr, const std::size_t align) noexcept {
  if (ptr == nullptr) {
    return 0U;
  }
#if defined(__APPLE__)
  (void)align;
  return malloc_size(ptr);
#elif defined(_WIN32)
  return _aligned_msize(ptr, align, 0U);
#elif defined(__linux__)
  (void)align;
  return malloc_usable_size(ptr);
#else
  (void)align;
  return 0U;
#endif
}
#endif  // !defined(OCTARINE_HAS_SANITIZER)

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)  // Structure padded due to alignas(64) ThreadAllocSlot cache-line alignment.
#endif

// 64-byte cache-line isolated per-thread monotonic counter slot.
// Only the owning thread writes to a claimed slot (single-writer relaxed load/store, zero CAS
// contention on ThreadPool workers); the main thread reads and merges all slots at frame boundaries.
// Slots remain monotonic across thread lifetimes so a thread exiting mid-frame never loses counts.
struct alignas(64) ThreadAllocSlot {
  std::atomic<bool> inUse{false};
  std::atomic<std::uint64_t> allocCount{0U};
  std::atomic<std::uint64_t> deallocCount{0U};
  std::atomic<std::uint64_t> allocBytes{0U};
  std::atomic<std::uint64_t> deallocBytes{0U};
};

struct OverflowAllocSlot {
  std::atomic<std::uint64_t> allocCount{0U};
  std::atomic<std::uint64_t> deallocCount{0U};
  std::atomic<std::uint64_t> allocBytes{0U};
  std::atomic<std::uint64_t> deallocBytes{0U};
};

struct ThreadSlotPool {
  std::array<ThreadAllocSlot, kMaxTrackedThreads> slots{};
  OverflowAllocSlot overflow{};
};

#ifdef _MSC_VER
#pragma warning(pop)
#endif

ThreadSlotPool& GetSlotPool() noexcept {
  static constinit ThreadSlotPool pool{};
  return pool;
}

std::atomic<bool>& TrackingEnabledFlag() noexcept {
  static constinit std::atomic<bool> enabled{false};
  return enabled;
}

// Reentrancy guard (trivial thread_local bool: no destructor, no __cxa_thread_atexit).
bool& InAllocRecordFlag() noexcept {
  thread_local bool inRecord = false;
  return inRecord;
}

#if !defined(OCTARINE_HAS_SANITIZER)
// Trivial thread_local tombstone set by ~ThreadSlotLease() so operator delete during static or
// earlier-constructed thread_local teardown never touches the destroyed ThreadSlotLease object.
bool& ThreadLeaseDestroyedFlag() noexcept {
  thread_local bool destroyed = false;
  return destroyed;
}

struct ThreadSlotLease {
  ThreadAllocSlot* slot = nullptr;
  bool initialized = false;

  ThreadSlotLease() noexcept = default;

  ~ThreadSlotLease() noexcept {
    ThreadLeaseDestroyedFlag() = true;
    if (slot != nullptr) {
      slot->inUse.store(false, std::memory_order_release);
      slot = nullptr;
    }
  }

  ThreadSlotLease(const ThreadSlotLease&) = delete;
  ThreadSlotLease& operator=(const ThreadSlotLease&) = delete;
  ThreadSlotLease(ThreadSlotLease&&) = delete;
  ThreadSlotLease& operator=(ThreadSlotLease&&) = delete;

  void EnsureClaimed() noexcept {
    if (initialized) {
      return;
    }
    initialized = true;
    auto& pool = GetSlotPool();
    for (auto& candidate : pool.slots) {
      if (!candidate.inUse.exchange(true, std::memory_order_acq_rel)) {
        slot = &candidate;
        return;
      }
    }
  }
};

ThreadSlotLease& CurrentThreadLease() noexcept {
  thread_local ThreadSlotLease lease{};
  return lease;
}

[[nodiscard]] bool ShouldRecordCppAlloc() noexcept {
  return TrackingEnabledFlag().load(std::memory_order_relaxed) && !InAllocRecordFlag();
}
#endif  // !defined(OCTARINE_HAS_SANITIZER)

struct PauseTrackingGuard {
  bool prev = false;
  PauseTrackingGuard() noexcept : prev(InAllocRecordFlag()) { InAllocRecordFlag() = true; }
  ~PauseTrackingGuard() noexcept { InAllocRecordFlag() = prev; }
  PauseTrackingGuard(const PauseTrackingGuard&) = delete;
  PauseTrackingGuard& operator=(const PauseTrackingGuard&) = delete;
  PauseTrackingGuard(PauseTrackingGuard&&) = delete;
  PauseTrackingGuard& operator=(PauseTrackingGuard&&) = delete;
};

#if !defined(OCTARINE_HAS_SANITIZER)
void RecordCppAlloc(const std::size_t reportedBytes) noexcept {
  if (!ShouldRecordCppAlloc()) {
    return;
  }
  InAllocRecordFlag() = true;
  ThreadAllocSlot* slot = nullptr;
  if (!ThreadLeaseDestroyedFlag()) {
    auto& lease = CurrentThreadLease();
    lease.EnsureClaimed();
    slot = lease.slot;
  }
  if (slot != nullptr) {
    const auto prevCount = slot->allocCount.load(std::memory_order_relaxed);
    slot->allocCount.store(prevCount + 1U, std::memory_order_relaxed);
    const auto prevBytes = slot->allocBytes.load(std::memory_order_relaxed);
    slot->allocBytes.store(prevBytes + static_cast<std::uint64_t>(reportedBytes), std::memory_order_relaxed);
  } else {
    auto& overflow = GetSlotPool().overflow;
    overflow.allocCount.fetch_add(1U, std::memory_order_relaxed);
    overflow.allocBytes.fetch_add(static_cast<std::uint64_t>(reportedBytes), std::memory_order_relaxed);
  }
  InAllocRecordFlag() = false;
}

void RecordCppDealloc(const std::size_t reportedBytes) noexcept {
  if (!ShouldRecordCppAlloc()) {
    return;
  }
  InAllocRecordFlag() = true;
  ThreadAllocSlot* slot = nullptr;
  if (!ThreadLeaseDestroyedFlag()) {
    auto& lease = CurrentThreadLease();
    lease.EnsureClaimed();
    slot = lease.slot;
  }
  if (slot != nullptr) {
    const auto prevCount = slot->deallocCount.load(std::memory_order_relaxed);
    slot->deallocCount.store(prevCount + 1U, std::memory_order_relaxed);
    const auto prevBytes = slot->deallocBytes.load(std::memory_order_relaxed);
    slot->deallocBytes.store(prevBytes + static_cast<std::uint64_t>(reportedBytes), std::memory_order_relaxed);
  } else {
    auto& overflow = GetSlotPool().overflow;
    overflow.deallocCount.fetch_add(1U, std::memory_order_relaxed);
    overflow.deallocBytes.fetch_add(static_cast<std::uint64_t>(reportedBytes), std::memory_order_relaxed);
  }
  InAllocRecordFlag() = false;
}
#endif  // !defined(OCTARINE_HAS_SANITIZER)

struct MergedCppCounters {
  std::uint64_t allocCount = 0U;
  std::uint64_t deallocCount = 0U;
  std::uint64_t allocBytes = 0U;
  std::uint64_t deallocBytes = 0U;
};

[[nodiscard]] MergedCppCounters MergeAllThreadCppCounters() noexcept {
  MergedCppCounters totals{};
  const auto& pool = GetSlotPool();
  for (const auto& slot : pool.slots) {
    totals.allocCount += slot.allocCount.load(std::memory_order_relaxed);
    totals.deallocCount += slot.deallocCount.load(std::memory_order_relaxed);
    totals.allocBytes += slot.allocBytes.load(std::memory_order_relaxed);
    totals.deallocBytes += slot.deallocBytes.load(std::memory_order_relaxed);
  }
  totals.allocCount += pool.overflow.allocCount.load(std::memory_order_relaxed);
  totals.deallocCount += pool.overflow.deallocCount.load(std::memory_order_relaxed);
  totals.allocBytes += pool.overflow.allocBytes.load(std::memory_order_relaxed);
  totals.deallocBytes += pool.overflow.deallocBytes.load(std::memory_order_relaxed);
  return totals;
}

struct LuaHookState {
  lua_State* lua = nullptr;
  lua_Alloc origFn = nullptr;
  void* origUd = nullptr;
  std::atomic<std::uint64_t> allocCount{0U};
  std::atomic<std::uint64_t> allocBytes{0U};
  std::atomic<std::uint64_t> freedBytes{0U};
};

LuaHookState& GetLuaHookState() noexcept {
  static constinit LuaHookState state{};
  return state;
}

void* TrackingLuaAlloc(void* ud, void* ptr, const std::size_t osize, const std::size_t nsize) {
  auto* st = static_cast<LuaHookState*>(ud);
  if (st == nullptr || st->origFn == nullptr) {
    return nullptr;
  }
  const bool track = TrackingEnabledFlag().load(std::memory_order_relaxed) && !InAllocRecordFlag();
  if (nsize == 0U) {
    if (track && ptr != nullptr) {
      st->freedBytes.fetch_add(static_cast<std::uint64_t>(osize), std::memory_order_relaxed);
    }
    return st->origFn(st->origUd, ptr, osize, 0U);
  }

  void* res = st->origFn(st->origUd, ptr, osize, nsize);
  if (track && res != nullptr) {
    if (ptr == nullptr) {
      st->allocCount.fetch_add(1U, std::memory_order_relaxed);
      st->allocBytes.fetch_add(static_cast<std::uint64_t>(nsize), std::memory_order_relaxed);
    } else if (nsize > osize) {
      st->allocCount.fetch_add(1U, std::memory_order_relaxed);
      st->allocBytes.fetch_add(static_cast<std::uint64_t>(nsize - osize), std::memory_order_relaxed);
    } else if (osize > nsize) {
      st->freedBytes.fetch_add(static_cast<std::uint64_t>(osize - nsize), std::memory_order_relaxed);
    }
  }
  return res;
}

struct MergedLuaCounters {
  std::uint64_t allocCount = 0U;
  std::uint64_t allocBytes = 0U;
  std::uint64_t freedBytes = 0U;
};

[[nodiscard]] MergedLuaCounters ReadLuaCounters() noexcept {
  const auto& st = GetLuaHookState();
  return MergedLuaCounters{
      st.allocCount.load(std::memory_order_relaxed),
      st.allocBytes.load(std::memory_order_relaxed),
      st.freedBytes.load(std::memory_order_relaxed),
  };
}

struct TrackerRuntimeState {
  bool inFrame = false;
  std::uint64_t currentFrameIndex = 0U;
  std::uint64_t warmupFrames = 0U;
  MergedCppCounters frameStartCpp{};
  MergedLuaCounters frameStartLua{};

  std::uint64_t totalFrames = 0U;
  std::uint64_t steadyFrames = 0U;
  std::uint64_t totalCppAllocs = 0U;
  std::uint64_t totalCppDeallocs = 0U;
  std::uint64_t totalCppBytes = 0U;
  std::uint64_t totalCppFreedBytes = 0U;
  std::uint64_t totalLuaAllocs = 0U;
  std::uint64_t totalLuaBytes = 0U;
  std::uint64_t totalLuaFreedBytes = 0U;

  std::uint64_t steadyCppAllocs = 0U;
  std::uint64_t steadyCppBytes = 0U;
  std::uint64_t steadyLuaAllocs = 0U;
  std::uint64_t steadyLuaBytes = 0U;
  double peakLuaHeapKb = 0.0;
  std::uint64_t maxFrameTotalAllocs = 0U;
  std::uint64_t maxFrameTotalBytes = 0U;

  // Fixed-capacity Top-20 spike ring (zero heap allocations during recording).
  std::array<octarine::FrameAllocSample, kTopSpikeCap> topSpikes{};
  std::size_t topSpikeCount = 0U;

  std::string outputPath{};
};

TrackerRuntimeState& GetTrackerState() {
  static TrackerRuntimeState state{};
  return state;
}

[[nodiscard]] std::uint64_t SaturatingSub(const std::uint64_t cur, const std::uint64_t prev) noexcept {
  return (cur >= prev) ? (cur - prev) : 0U;
}

[[nodiscard]] bool SampleRanksHigher(const octarine::FrameAllocSample& lhs,
                                     const octarine::FrameAllocSample& rhs) noexcept {
  const std::uint64_t lhsAllocs = lhs.cppAllocs + lhs.luaAllocs;
  const std::uint64_t rhsAllocs = rhs.cppAllocs + rhs.luaAllocs;
  if (lhsAllocs != rhsAllocs) {
    return lhsAllocs > rhsAllocs;
  }
  const std::uint64_t lhsBytes = lhs.cppBytes + lhs.luaBytes;
  const std::uint64_t rhsBytes = rhs.cppBytes + rhs.luaBytes;
  if (lhsBytes != rhsBytes) {
    return lhsBytes > rhsBytes;
  }
  return lhs.frameMs > rhs.frameMs;
}

void ConsiderTopSpike(TrackerRuntimeState& st, const octarine::FrameAllocSample& sample) noexcept {
  if (st.topSpikeCount < kTopSpikeCap) {
    st.topSpikes[st.topSpikeCount++] = sample;
    return;
  }
  std::size_t worstIdx = 0U;
  for (std::size_t i = 1U; i < kTopSpikeCap; ++i) {
    if (SampleRanksHigher(st.topSpikes[worstIdx], st.topSpikes[i])) {
      worstIdx = i;
    }
  }
  if (SampleRanksHigher(sample, st.topSpikes[worstIdx])) {
    st.topSpikes[worstIdx] = sample;
  }
}

[[nodiscard]] double SanitizeFinite(const double v) noexcept { return std::isfinite(v) ? v : 0.0; }

// Implementation functions wired into octarine::detail::MutableFrameAllocHooks().

void ImplEnable(const bool enabled) noexcept { TrackingEnabledFlag().store(enabled, std::memory_order_release); }

bool ImplIsEnabled() noexcept { return TrackingEnabledFlag().load(std::memory_order_acquire); }

void ImplSetWarmupFrames(const std::uint64_t frames) noexcept {
  const PauseTrackingGuard guard;
  GetTrackerState().warmupFrames = frames;
}

void ImplSetOutputPath(const std::string_view path) {
  const PauseTrackingGuard guard;
  GetTrackerState().outputPath = std::string(path);
}

void ImplReset() noexcept {
  const PauseTrackingGuard guard;
  auto& st = GetTrackerState();
  st.inFrame = false;
  st.currentFrameIndex = 0U;
  st.frameStartCpp = MergeAllThreadCppCounters();
  st.frameStartLua = ReadLuaCounters();
  st.totalFrames = 0U;
  st.steadyFrames = 0U;
  st.totalCppAllocs = 0U;
  st.totalCppDeallocs = 0U;
  st.totalCppBytes = 0U;
  st.totalCppFreedBytes = 0U;
  st.totalLuaAllocs = 0U;
  st.totalLuaBytes = 0U;
  st.totalLuaFreedBytes = 0U;
  st.steadyCppAllocs = 0U;
  st.steadyCppBytes = 0U;
  st.steadyLuaAllocs = 0U;
  st.steadyLuaBytes = 0U;
  st.peakLuaHeapKb = 0.0;
  st.maxFrameTotalAllocs = 0U;
  st.maxFrameTotalBytes = 0U;
  st.topSpikeCount = 0U;
}

void ImplConfigureFromEnv() {
  const PauseTrackingGuard guard;
  const std::string traceVal = octarine::GetEnvVar("OCTARINE_ALLOC_TRACE");
  if (traceVal == "1" || traceVal == "true" || traceVal == "TRUE" || traceVal == "on") {
    ImplEnable(true);
  }
  if (const std::string outPath = octarine::GetEnvVar("OCTARINE_ALLOC_TRACE_OUT"); !outPath.empty()) {
    GetTrackerState().outputPath = outPath;
  }
  if (const std::string warmupStr = octarine::GetEnvVar("OCTARINE_ALLOC_TRACE_WARMUP"); !warmupStr.empty()) {
    std::uint64_t parsed = 0U;
    const auto [ptr, ec] = std::from_chars(warmupStr.data(), warmupStr.data() + warmupStr.size(), parsed);
    if (ec == std::errc{} && ptr == warmupStr.data() + warmupStr.size()) {
      GetTrackerState().warmupFrames = parsed;
    }
  }
}

void ImplInstallLuaHook(lua_State* lua) noexcept {
  if (lua == nullptr) {
    return;
  }
  auto& st = GetLuaHookState();
  if (st.lua != nullptr && st.lua != lua) {
    return;
  }
  void* curUd = nullptr;
  const lua_Alloc curFn = lua_getallocf(lua, &curUd);
  if (curFn == nullptr || (curFn == &TrackingLuaAlloc && curUd == &st)) {
    return;
  }
  st.lua = lua;
  st.origFn = curFn;
  st.origUd = curUd;
  lua_setallocf(lua, &TrackingLuaAlloc, &st);
}

void ImplUninstallLuaHook(lua_State* lua) noexcept {
  if (lua == nullptr) {
    return;
  }
  auto& st = GetLuaHookState();
  if (st.lua != lua || st.origFn == nullptr) {
    return;
  }
  void* curUd = nullptr;
  const lua_Alloc curFn = lua_getallocf(lua, &curUd);
  if (curFn != &TrackingLuaAlloc || curUd != &st) {
    return;
  }
  lua_setallocf(lua, st.origFn, st.origUd);
  st.lua = nullptr;
  st.origFn = nullptr;
  st.origUd = nullptr;
}

void ImplBeginFrame(const std::uint64_t frameIndex) noexcept {
  if (!ImplIsEnabled()) {
    return;
  }
  auto& st = GetTrackerState();
  st.currentFrameIndex = frameIndex;
  st.frameStartCpp = MergeAllThreadCppCounters();
  st.frameStartLua = ReadLuaCounters();
  st.inFrame = true;
}

void ImplEndFrame(const double frameMs, lua_State* lua) noexcept {
  if (!ImplIsEnabled()) {
    return;
  }
  auto& st = GetTrackerState();
  if (!st.inFrame) {
    return;
  }
  st.inFrame = false;

  const MergedCppCounters endCpp = MergeAllThreadCppCounters();
  const MergedLuaCounters endLua = ReadLuaCounters();

  octarine::FrameAllocSample sample{};
  sample.frameIndex = st.currentFrameIndex;
  sample.frameMs = SanitizeFinite(frameMs);
  sample.cppAllocs = SaturatingSub(endCpp.allocCount, st.frameStartCpp.allocCount);
  sample.cppDeallocs = SaturatingSub(endCpp.deallocCount, st.frameStartCpp.deallocCount);
  sample.cppBytes = SaturatingSub(endCpp.allocBytes, st.frameStartCpp.allocBytes);
  sample.cppFreedBytes = SaturatingSub(endCpp.deallocBytes, st.frameStartCpp.deallocBytes);
  sample.luaAllocs = SaturatingSub(endLua.allocCount, st.frameStartLua.allocCount);
  sample.luaBytes = SaturatingSub(endLua.allocBytes, st.frameStartLua.allocBytes);
  sample.luaFreedBytes = SaturatingSub(endLua.freedBytes, st.frameStartLua.freedBytes);

  if (lua != nullptr) {
    const int kb = lua_gc(lua, LUA_GCCOUNT, 0);
    const int remBytes = lua_gc(lua, LUA_GCCOUNTB, 0);
    if (kb >= 0 && remBytes >= 0) {
      sample.luaHeapKb = static_cast<double>(kb) + (static_cast<double>(remBytes) / kBytesPerKiB);
    }
  }

  ++st.totalFrames;
  st.totalCppAllocs += sample.cppAllocs;
  st.totalCppDeallocs += sample.cppDeallocs;
  st.totalCppBytes += sample.cppBytes;
  st.totalCppFreedBytes += sample.cppFreedBytes;
  st.totalLuaAllocs += sample.luaAllocs;
  st.totalLuaBytes += sample.luaBytes;
  st.totalLuaFreedBytes += sample.luaFreedBytes;

  if (st.totalFrames > st.warmupFrames) {
    ++st.steadyFrames;
    st.steadyCppAllocs += sample.cppAllocs;
    st.steadyCppBytes += sample.cppBytes;
    st.steadyLuaAllocs += sample.luaAllocs;
    st.steadyLuaBytes += sample.luaBytes;
  }

  st.peakLuaHeapKb = std::max(st.peakLuaHeapKb, sample.luaHeapKb);
  st.maxFrameTotalAllocs = std::max(st.maxFrameTotalAllocs, sample.cppAllocs + sample.luaAllocs);
  st.maxFrameTotalBytes = std::max(st.maxFrameTotalBytes, sample.cppBytes + sample.luaBytes);
  ConsiderTopSpike(st, sample);
}

octarine::FrameAllocSummary ImplGetSummary() noexcept {
  const auto& st = GetTrackerState();
  octarine::FrameAllocSummary out{};
  out.totalFrames = st.totalFrames;
  out.warmupFramesSkipped = std::min(st.totalFrames, st.warmupFrames);
  out.steadyFrames = st.steadyFrames;
  out.totalCppAllocs = st.totalCppAllocs;
  out.totalCppDeallocs = st.totalCppDeallocs;
  out.totalCppBytes = st.totalCppBytes;
  out.totalCppFreedBytes = st.totalCppFreedBytes;
  out.totalLuaAllocs = st.totalLuaAllocs;
  out.totalLuaBytes = st.totalLuaBytes;
  out.totalLuaFreedBytes = st.totalLuaFreedBytes;
  out.peakLuaHeapKb = st.peakLuaHeapKb;
  out.maxFrameTotalAllocs = st.maxFrameTotalAllocs;
  out.maxFrameTotalBytes = st.maxFrameTotalBytes;

  const std::uint64_t denomFrames = (st.steadyFrames > 0U) ? st.steadyFrames : st.totalFrames;
  if (denomFrames > 0U) {
    const auto d = static_cast<double>(denomFrames);
    const std::uint64_t cppA = (st.steadyFrames > 0U) ? st.steadyCppAllocs : st.totalCppAllocs;
    const std::uint64_t cppB = (st.steadyFrames > 0U) ? st.steadyCppBytes : st.totalCppBytes;
    const std::uint64_t luaA = (st.steadyFrames > 0U) ? st.steadyLuaAllocs : st.totalLuaAllocs;
    const std::uint64_t luaB = (st.steadyFrames > 0U) ? st.steadyLuaBytes : st.totalLuaBytes;
    out.avgCppAllocsPerFrame = static_cast<double>(cppA) / d;
    out.avgCppBytesPerFrame = static_cast<double>(cppB) / d;
    out.avgLuaAllocsPerFrame = static_cast<double>(luaA) / d;
    out.avgLuaBytesPerFrame = static_cast<double>(luaB) / d;
  }
  return out;
}

std::vector<octarine::FrameAllocSample> ImplGetTopSpikeFrames() {
  const PauseTrackingGuard guard;
  const auto& st = GetTrackerState();
  std::vector<octarine::FrameAllocSample> result(st.topSpikes.begin(),
                                                 st.topSpikes.begin() + static_cast<std::ptrdiff_t>(st.topSpikeCount));
  std::ranges::sort(result, SampleRanksHigher);
  return result;
}

std::string ImplFormatSummary() {
  const PauseTrackingGuard guard;
  const auto s = ImplGetSummary();
  const auto spikes = ImplGetTopSpikeFrames();
  std::ostringstream os;
  os.imbue(std::locale::classic());
  os << std::fixed << std::setprecision(2);
  os << "FrameAllocTracker: frames=" << s.totalFrames << " (steady=" << s.steadyFrames
     << ", warmup_skipped=" << s.warmupFramesSkipped << ")"
     << " cpp_avg=" << s.avgCppAllocsPerFrame << " allocs/frame (" << s.avgCppBytesPerFrame << " B/frame)"
     << " lua_avg=" << s.avgLuaAllocsPerFrame << " allocs/frame (" << s.avgLuaBytesPerFrame << " B/frame)"
     << " peak_lua_kb=" << s.peakLuaHeapKb << " max_frame_allocs=" << s.maxFrameTotalAllocs
     << " max_frame_bytes=" << s.maxFrameTotalBytes;
  if (!spikes.empty()) {
    const auto& top = spikes.front();
    os << " worst_frame=#" << top.frameIndex << " (" << top.frameMs << " ms, cpp=" << top.cppAllocs << "/"
       << top.cppBytes << " B, lua=" << top.luaAllocs << "/" << top.luaBytes << " B)";
  }
  return os.str();
}

std::string ImplToJsonString() {
  const PauseTrackingGuard guard;
  const auto s = ImplGetSummary();
  const auto spikes = ImplGetTopSpikeFrames();

  std::ostringstream os;
  os.imbue(std::locale::classic());
  os << std::fixed << std::setprecision(3);
  os << "{\n";
  os << "  \"summary\": {\n";
  os << "    \"total_frames\": " << s.totalFrames << ",\n";
  os << "    \"warmup_frames_skipped\": " << s.warmupFramesSkipped << ",\n";
  os << "    \"steady_frames\": " << s.steadyFrames << ",\n";
  os << "    \"total_cpp_allocs\": " << s.totalCppAllocs << ",\n";
  os << "    \"total_cpp_deallocs\": " << s.totalCppDeallocs << ",\n";
  os << "    \"total_cpp_bytes\": " << s.totalCppBytes << ",\n";
  os << "    \"total_cpp_freed_bytes\": " << s.totalCppFreedBytes << ",\n";
  os << "    \"total_lua_allocs\": " << s.totalLuaAllocs << ",\n";
  os << "    \"total_lua_bytes\": " << s.totalLuaBytes << ",\n";
  os << "    \"total_lua_freed_bytes\": " << s.totalLuaFreedBytes << ",\n";
  os << "    \"avg_cpp_allocs_per_frame\": " << SanitizeFinite(s.avgCppAllocsPerFrame) << ",\n";
  os << "    \"avg_cpp_bytes_per_frame\": " << SanitizeFinite(s.avgCppBytesPerFrame) << ",\n";
  os << "    \"avg_lua_allocs_per_frame\": " << SanitizeFinite(s.avgLuaAllocsPerFrame) << ",\n";
  os << "    \"avg_lua_bytes_per_frame\": " << SanitizeFinite(s.avgLuaBytesPerFrame) << ",\n";
  os << "    \"peak_lua_heap_kb\": " << SanitizeFinite(s.peakLuaHeapKb) << ",\n";
  os << "    \"max_frame_total_allocs\": " << s.maxFrameTotalAllocs << ",\n";
  os << "    \"max_frame_total_bytes\": " << s.maxFrameTotalBytes << "\n";
  os << "  },\n";
  os << "  \"top_spike_frames\": [";
  for (std::size_t i = 0U; i < spikes.size(); ++i) {
    const auto& f = spikes[i];
    if (i > 0U) {
      os << ",";
    }
    os << "\n    {"
       << "\"frame_index\": " << f.frameIndex << ", \"frame_ms\": " << SanitizeFinite(f.frameMs)
       << ", \"cpp_allocs\": " << f.cppAllocs << ", \"cpp_deallocs\": " << f.cppDeallocs
       << ", \"cpp_bytes\": " << f.cppBytes << ", \"cpp_freed_bytes\": " << f.cppFreedBytes
       << ", \"lua_allocs\": " << f.luaAllocs << ", \"lua_bytes\": " << f.luaBytes
       << ", \"lua_freed_bytes\": " << f.luaFreedBytes << ", \"lua_heap_kb\": " << SanitizeFinite(f.luaHeapKb) << "}";
  }
  if (!spikes.empty()) {
    os << "\n  ";
  }
  os << "]\n";
  os << "}\n";
  return os.str();
}

bool ImplDumpJson(const std::string_view path) {
  const PauseTrackingGuard guard;
  if (path.empty()) {
    return false;
  }
  std::error_code ec;
  const std::filesystem::path fsPath = octarine::Utf8Path(path);
  if (fsPath.has_parent_path()) {
    std::filesystem::create_directories(fsPath.parent_path(), ec);
  }
  std::ofstream out(fsPath, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    return false;
  }
  const std::string json = ImplToJsonString();
  out.write(json.data(), static_cast<std::streamsize>(json.size()));
  return out.good();
}

void ImplDumpOnShutdown() {
  const PauseTrackingGuard guard;
  const auto& st = GetTrackerState();
  if (!ImplIsEnabled() && st.totalFrames == 0U) {
    return;
  }
  if (st.totalFrames > 0U) {
    Logger::Info(ImplFormatSummary());
  }
  if (!st.outputPath.empty()) {
    if (ImplDumpJson(st.outputPath)) {
      Logger::Info("FrameAllocTracker: wrote allocation report to " + st.outputPath);
    } else {
      Logger::Warn("FrameAllocTracker: failed to write allocation report to " + st.outputPath);
    }
  }
}

#if defined(OCTARINE_ALLOC_TRACKING)
struct FrameAllocHooksRegistrar {
  FrameAllocHooksRegistrar() noexcept {
    auto& hooks = octarine::detail::MutableFrameAllocHooks();
    hooks.configureFromEnv = &ImplConfigureFromEnv;
    hooks.enable = &ImplEnable;
    hooks.isEnabled = &ImplIsEnabled;
    hooks.setWarmupFrames = &ImplSetWarmupFrames;
    hooks.setOutputPath = &ImplSetOutputPath;
    hooks.reset = &ImplReset;
    hooks.installLuaHook = &ImplInstallLuaHook;
    hooks.uninstallLuaHook = &ImplUninstallLuaHook;
    hooks.beginFrame = &ImplBeginFrame;
    hooks.endFrame = &ImplEndFrame;
    hooks.getSummary = &ImplGetSummary;
    hooks.getTopSpikeFrames = &ImplGetTopSpikeFrames;
    hooks.formatSummary = &ImplFormatSummary;
    hooks.toJsonString = &ImplToJsonString;
    hooks.dumpJson = &ImplDumpJson;
    hooks.dumpOnShutdown = &ImplDumpOnShutdown;
  }
};

const FrameAllocHooksRegistrar kFrameAllocHooksRegistrar{};
#endif

// =============================================================================
// Global operator new / operator delete helpers
// =============================================================================

#if !defined(OCTARINE_HAS_SANITIZER)
// NOLINTBEGIN(cppcoreguidelines-no-malloc) -- global operator new/delete overrides require malloc/free
[[nodiscard]] void* AllocUnalignedNoThrow(const std::size_t size) noexcept {
  const std::size_t allocSize = (size == 0U) ? 1U : size;
  void* ptr = std::malloc(allocSize);
  if (ptr != nullptr && ShouldRecordCppAlloc()) {
    const std::size_t actual = PlatformAllocSize(ptr);
    RecordCppAlloc(actual > 0U ? actual : allocSize);
  }
  return ptr;
}

[[nodiscard]] void* AllocUnalignedThrowing(const std::size_t size) {
  while (true) {
    if (void* ptr = AllocUnalignedNoThrow(size); ptr != nullptr) {
      return ptr;
    }
    if (const std::new_handler handler = std::get_new_handler(); handler != nullptr) {
      handler();
    } else {
      throw std::bad_alloc();
    }
  }
}

[[nodiscard]] void* AllocAlignedNoThrow(const std::size_t size, const std::size_t rawAlign) noexcept {
  const std::size_t allocSize = (size == 0U) ? 1U : size;
  const std::size_t minAlign = std::max(rawAlign, sizeof(void*));
  constexpr std::size_t kMaxPowerOfTwo = std::size_t{1U} << ((sizeof(std::size_t) * 8U) - 1U);
  if (minAlign > kMaxPowerOfTwo) {
    return nullptr;
  }
  const std::size_t effectiveAlign = std::has_single_bit(minAlign) ? minAlign : std::bit_ceil(minAlign);
  void* ptr = nullptr;
#if defined(_WIN32)
  ptr = _aligned_malloc(allocSize, effectiveAlign);
#else
  if (posix_memalign(&ptr, effectiveAlign, allocSize) != 0) {
    ptr = nullptr;
  }
#endif
  if (ptr != nullptr && ShouldRecordCppAlloc()) {
    const std::size_t actual = PlatformAlignedAllocSize(ptr, effectiveAlign);
    RecordCppAlloc(actual > 0U ? actual : allocSize);
  }
  return ptr;
}

[[nodiscard]] void* AllocAlignedThrowing(const std::size_t size, const std::size_t rawAlign) {
  while (true) {
    if (void* ptr = AllocAlignedNoThrow(size, rawAlign); ptr != nullptr) {
      return ptr;
    }
    if (const std::new_handler handler = std::get_new_handler(); handler != nullptr) {
      handler();
    } else {
      throw std::bad_alloc();
    }
  }
}

void FreeUnaligned(void* ptr, const std::size_t hintSize) noexcept {
  if (ptr == nullptr) {
    return;
  }
  if (ShouldRecordCppAlloc()) {
    const std::size_t actual = PlatformAllocSize(ptr);
    RecordCppDealloc(actual > 0U ? actual : hintSize);
  }
  std::free(ptr);
}

void FreeAligned(void* ptr, const std::size_t hintSize, const std::size_t rawAlign) noexcept {
  if (ptr == nullptr) {
    return;
  }
  if (ShouldRecordCppAlloc()) {
    const std::size_t minAlign = std::max(rawAlign, sizeof(void*));
    const std::size_t effectiveAlign = std::has_single_bit(minAlign) ? minAlign : std::bit_ceil(minAlign);
    const std::size_t actual = PlatformAlignedAllocSize(ptr, effectiveAlign);
    RecordCppDealloc(actual > 0U ? actual : hintSize);
  }
#if defined(_WIN32)
  _aligned_free(ptr);
#else
  std::free(ptr);
#endif
}
// NOLINTEND(cppcoreguidelines-no-malloc)
#endif

}  // namespace

// =============================================================================
// Global operator new / operator delete overrides (visibility("default"))
// =============================================================================

#if !defined(OCTARINE_HAS_SANITIZER)

OCTARINE_FRAME_ALLOC_EXPORT void* operator new(std::size_t size) { return AllocUnalignedThrowing(size); }

OCTARINE_FRAME_ALLOC_EXPORT void* operator new[](std::size_t size) { return AllocUnalignedThrowing(size); }

OCTARINE_FRAME_ALLOC_EXPORT void* operator new(std::size_t size, const std::nothrow_t& /*tag*/) noexcept {
  return AllocUnalignedNoThrow(size);
}

OCTARINE_FRAME_ALLOC_EXPORT void* operator new[](std::size_t size, const std::nothrow_t& /*tag*/) noexcept {
  return AllocUnalignedNoThrow(size);
}

OCTARINE_FRAME_ALLOC_EXPORT void* operator new(std::size_t size, std::align_val_t al) {
  return AllocAlignedThrowing(size, static_cast<std::size_t>(al));
}

OCTARINE_FRAME_ALLOC_EXPORT void* operator new[](std::size_t size, std::align_val_t al) {
  return AllocAlignedThrowing(size, static_cast<std::size_t>(al));
}

OCTARINE_FRAME_ALLOC_EXPORT void* operator new(std::size_t size, std::align_val_t al,
                                               const std::nothrow_t& /*tag*/) noexcept {
  return AllocAlignedNoThrow(size, static_cast<std::size_t>(al));
}

OCTARINE_FRAME_ALLOC_EXPORT void* operator new[](std::size_t size, std::align_val_t al,
                                                 const std::nothrow_t& /*tag*/) noexcept {
  return AllocAlignedNoThrow(size, static_cast<std::size_t>(al));
}

OCTARINE_FRAME_ALLOC_EXPORT void operator delete(void* ptr) noexcept { FreeUnaligned(ptr, 0U); }

OCTARINE_FRAME_ALLOC_EXPORT void operator delete[](void* ptr) noexcept { FreeUnaligned(ptr, 0U); }

OCTARINE_FRAME_ALLOC_EXPORT void operator delete(void* ptr, std::size_t size) noexcept { FreeUnaligned(ptr, size); }

OCTARINE_FRAME_ALLOC_EXPORT void operator delete[](void* ptr, std::size_t size) noexcept { FreeUnaligned(ptr, size); }

OCTARINE_FRAME_ALLOC_EXPORT void operator delete(void* ptr, const std::nothrow_t& /*tag*/) noexcept {
  FreeUnaligned(ptr, 0U);
}

OCTARINE_FRAME_ALLOC_EXPORT void operator delete[](void* ptr, const std::nothrow_t& /*tag*/) noexcept {
  FreeUnaligned(ptr, 0U);
}

OCTARINE_FRAME_ALLOC_EXPORT void operator delete(void* ptr, std::align_val_t al) noexcept {
  FreeAligned(ptr, 0U, static_cast<std::size_t>(al));
}

OCTARINE_FRAME_ALLOC_EXPORT void operator delete[](void* ptr, std::align_val_t al) noexcept {
  FreeAligned(ptr, 0U, static_cast<std::size_t>(al));
}

OCTARINE_FRAME_ALLOC_EXPORT void operator delete(void* ptr, std::size_t size, std::align_val_t al) noexcept {
  FreeAligned(ptr, size, static_cast<std::size_t>(al));
}

OCTARINE_FRAME_ALLOC_EXPORT void operator delete[](void* ptr, std::size_t size, std::align_val_t al) noexcept {
  FreeAligned(ptr, size, static_cast<std::size_t>(al));
}

OCTARINE_FRAME_ALLOC_EXPORT void operator delete(void* ptr, std::align_val_t al,
                                                 const std::nothrow_t& /*tag*/) noexcept {
  FreeAligned(ptr, 0U, static_cast<std::size_t>(al));
}

OCTARINE_FRAME_ALLOC_EXPORT void operator delete[](void* ptr, std::align_val_t al,
                                                   const std::nothrow_t& /*tag*/) noexcept {
  FreeAligned(ptr, 0U, static_cast<std::size_t>(al));
}

#endif
