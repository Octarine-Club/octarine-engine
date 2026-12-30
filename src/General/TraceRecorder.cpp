#include "General/TraceRecorder.h"

#ifdef OCTARINE_PROFILING

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "General/Utf8Path.h"

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace octarine {

namespace {

constexpr std::size_t kMinRingCapacity = 16;
constexpr std::size_t kMaxRingCapacity = std::size_t{1} << 22U;
constexpr std::uint32_t kFrozenMask = 0x80000000U;
constexpr std::uint32_t kWritingCountMask = 0x7FFFFFFFU;
constexpr std::uint32_t kWritingInc = 1U;
constexpr std::size_t kJsonWriteChunkBytes = std::size_t{64} * std::size_t{1024};

std::uint32_t CurrentProcessId() noexcept {
#ifdef _WIN32
  return static_cast<std::uint32_t>(_getpid());
#else
  return static_cast<std::uint32_t>(getpid());
#endif
}

std::size_t NormalizeRingCapacity(const std::size_t requested) noexcept {
  if (requested == 0) {
    return TraceRecorder::kDefaultRingCapacity;
  }
  const std::size_t clamped = std::clamp(requested, kMinRingCapacity, kMaxRingCapacity);
  return std::bit_ceil(clamped);
}

template <std::size_t N>
void CopyTruncated(std::array<char, N>& dst, const char* src) noexcept {
  if (src == nullptr) {
    dst[0] = '\0';
    return;
  }
  std::size_t i = 0;
  while (i + 1 < N && src[i] != '\0') {
    dst[i] = src[i];
    ++i;
  }
  dst[i] = '\0';
}

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)  // Structure padded due to alignas(64) gate cache-line alignment.
#endif

struct ThreadSlot {
  explicit ThreadSlot(const std::uint32_t threadId, const std::uint64_t gen, const std::size_t capacity)
      : ring(capacity), mask(capacity - 1), sessionGen(gen), tid(threadId) {}

  // Per-slot gate: bit 31 = frozen (draining/ended), bits 0..30 = active writer count (0 or 1).
  // Kept on its own cache line so writer threads do not false-share with global state.
  alignas(64) std::atomic<std::uint32_t> gate{0};
  std::vector<TraceEvent> ring;
  std::size_t mask{0};
  std::uint64_t writeCount{0};
  std::uint64_t sessionGen{0};
  std::uint32_t tid{0};
};

#ifdef _MSC_VER
#pragma warning(pop)
#endif

void FreezeSlot(ThreadSlot& slot) noexcept {
  slot.gate.fetch_or(kFrozenMask, std::memory_order_acq_rel);
  while ((slot.gate.load(std::memory_order_acquire) & kWritingCountMask) != 0U) {
    std::this_thread::yield();
  }
}

void UnfreezeSlot(ThreadSlot& slot) noexcept { slot.gate.fetch_and(~kFrozenMask, std::memory_order_release); }

void CopySlotEvents(const ThreadSlot& slot, std::vector<TraceEvent>& out) {
  const std::size_t cap = slot.ring.size();
  if (cap == 0 || slot.writeCount == 0) {
    return;
  }
  const std::uint64_t total = slot.writeCount;
  const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(total, cap));
  const std::size_t startIdx = (total > cap) ? static_cast<std::size_t>((total - cap) & slot.mask) : 0U;
  out.reserve(out.size() + count);
  for (std::size_t i = 0; i < count; ++i) {
    out.push_back(slot.ring[(startIdx + i) & slot.mask]);
  }
}

struct TraceRecorderState {
  std::atomic<std::uint64_t> sessionGen{0};
  std::atomic<std::uint32_t> nextTid{1};

  std::mutex mutex;
  std::uint64_t sessionStartNs{0};
  std::size_t ringCapacity{TraceRecorder::kDefaultRingCapacity};
  std::vector<std::shared_ptr<ThreadSlot>> activeSlots;
  std::vector<TraceEvent> retiredEvents;
  std::map<std::uint32_t, std::string> threadNames;
};

std::atomic<bool>& ActiveFlag() noexcept {
  static std::atomic<bool> active{false};
  return active;
}

const std::shared_ptr<TraceRecorderState>& SharedState() {
  static const auto state = std::make_shared<TraceRecorderState>();
  return state;
}

struct ThreadSlotAnchor {
  std::weak_ptr<TraceRecorderState> stateWeak;
  std::shared_ptr<ThreadSlot> slot;
  std::uint64_t sessionGen{0};
  std::uint32_t tid{0};

  ThreadSlotAnchor() : stateWeak(SharedState()) {
    if (const auto state = stateWeak.lock()) {
      tid = state->nextTid.fetch_add(1, std::memory_order_relaxed);
    }
  }

  ThreadSlotAnchor(const ThreadSlotAnchor&) = delete;
  ThreadSlotAnchor& operator=(const ThreadSlotAnchor&) = delete;
  ThreadSlotAnchor(ThreadSlotAnchor&&) = delete;
  ThreadSlotAnchor& operator=(ThreadSlotAnchor&&) = delete;

  ~ThreadSlotAnchor() {
    try {
      if (!slot) {
        return;
      }
      const auto state = stateWeak.lock();
      if (!state) {
        return;
      }
      const std::scoped_lock lock(state->mutex);
      const auto it = std::ranges::find(state->activeSlots, slot);
      if (it != state->activeSlots.end()) {
        FreezeSlot(*slot);
        if (slot->sessionGen == state->sessionGen.load(std::memory_order_relaxed)) {
          CopySlotEvents(*slot, state->retiredEvents);
        }
        slot->writeCount = 0;
        state->activeSlots.erase(it);
      }
    } catch (...) {
      std::fputs("TraceRecorder: thread teardown flush failed\n", stderr);
    }
  }
};

ThreadSlotAnchor& GetThreadAnchor() {
  thread_local ThreadSlotAnchor anchor;
  return anchor;
}

ThreadSlot* EnsureActiveThreadSlot(TraceRecorderState& state, ThreadSlotAnchor& anchor, const std::uint64_t gen) {
  if (anchor.slot && anchor.sessionGen == gen) {
    return anchor.slot.get();
  }
  const std::scoped_lock lock(state.mutex);
  if (!ActiveFlag().load(std::memory_order_acquire) || state.sessionGen.load(std::memory_order_relaxed) != gen) {
    return nullptr;
  }
  if (anchor.slot) {
    const auto it = std::ranges::find(state.activeSlots, anchor.slot);
    if (it != state.activeSlots.end()) {
      state.activeSlots.erase(it);
    }
  }
  auto newSlot = std::make_shared<ThreadSlot>(anchor.tid, gen, state.ringCapacity);
  state.activeSlots.push_back(newSlot);
  anchor.slot = std::move(newSlot);
  anchor.sessionGen = gen;
  return anchor.slot.get();
}

void AppendEscapedJsonString(std::string& out, const char* text) {
  out.push_back('"');
  if (text != nullptr) {
    constexpr std::array<char, 16> kHexDigits = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                 '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    for (const char* p = text; *p != '\0'; ++p) {
      const auto ch = static_cast<unsigned char>(*p);
      switch (ch) {
        case '"':
          out += "\\\"";
          break;
        case '\\':
          out += "\\\\";
          break;
        case '\b':
          out += "\\b";
          break;
        case '\f':
          out += "\\f";
          break;
        case '\n':
          out += "\\n";
          break;
        case '\r':
          out += "\\r";
          break;
        case '\t':
          out += "\\t";
          break;
        default:
          if (ch < 0x20U) {
            const auto code = static_cast<unsigned int>(ch);
            out += "\\u00";
            out.push_back(kHexDigits[(code >> 4U) & 0x0FU]);
            out.push_back(kHexDigits[code & 0x0FU]);
          } else {
            out.push_back(static_cast<char>(ch));
          }
          break;
      }
    }
  }
  out.push_back('"');
}

void AppendUnsigned(std::string& out, std::uint64_t value) {
  if (value == 0ULL) {
    out.push_back('0');
    return;
  }
  std::array<char, 24> digits{};
  std::size_t len = 0;
  while (value != 0ULL) {
    digits[len++] = static_cast<char>('0' + (value % 10ULL));
    value /= 10ULL;
  }
  while (len > 0) {
    out.push_back(digits[--len]);
  }
}

void AppendSigned(std::string& out, const std::int64_t value) {
  if (value < 0) {
    out.push_back('-');
    // Compute magnitude in uint64_t to avoid UB on INT64_MIN.
    const std::uint64_t magnitude = static_cast<std::uint64_t>(-(value + 1)) + 1ULL;
    AppendUnsigned(out, magnitude);
    return;
  }
  AppendUnsigned(out, static_cast<std::uint64_t>(value));
}

// Formats nanoseconds as exact locale-independent microseconds with 3 fractional digits (us.nnn).
void AppendMicrosFromNs(std::string& out, const std::uint64_t ns) {
  const std::uint64_t wholeUs = ns / 1000ULL;
  const std::uint64_t remNs = ns % 1000ULL;
  AppendUnsigned(out, wholeUs);
  out.push_back('.');
  out.push_back(static_cast<char>('0' + (remNs / 100ULL)));
  out.push_back(static_cast<char>('0' + ((remNs / 10ULL) % 10ULL)));
  out.push_back(static_cast<char>('0' + (remNs % 10ULL)));
}

void AppendThreadMetadataEvent(std::string& out, const std::uint32_t pid, const std::uint32_t tid,
                               const std::string& threadName, bool& firstEvent) {
  if (!firstEvent) {
    out += ",\n";
  }
  firstEvent = false;
  out += R"({"name":"thread_name","ph":"M","pid":)";
  AppendUnsigned(out, pid);
  out += R"(,"tid":)";
  AppendUnsigned(out, tid);
  out += R"(,"args":{"name":)";
  AppendEscapedJsonString(out, threadName.c_str());
  out += "}}";
}

void AppendTraceEventJson(std::string& out, const TraceEvent& ev, const std::uint32_t pid, const std::uint64_t baseNs,
                          bool& firstEvent) {
  if (!firstEvent) {
    out += ",\n";
  }
  firstEvent = false;
  const std::uint64_t relNs = (ev.tsNs >= baseNs) ? (ev.tsNs - baseNs) : 0ULL;
  const std::array<char, 2> phStr{ev.ph, '\0'};

  out += R"({"name":)";
  AppendEscapedJsonString(out, ev.name.data());
  out += R"(,"cat":)";
  AppendEscapedJsonString(out, ev.cat.data());
  out += R"(,"ph":)";
  AppendEscapedJsonString(out, phStr.data());
  out += R"(,"pid":)";
  AppendUnsigned(out, pid);
  out += R"(,"tid":)";
  AppendUnsigned(out, ev.tid);
  out += R"(,"ts":)";
  AppendMicrosFromNs(out, relNs);

  if (ev.ph == 'X') {
    out += R"(,"dur":)";
    AppendMicrosFromNs(out, ev.durNs);
    out += R"(,"args":{})";
  } else if (ev.ph == 'C') {
    out += R"(,"args":{"value":)";
    AppendSigned(out, ev.counterVal);
    out += "}}";
    return;
  } else {
    out += R"(,"args":{})";
  }
  out.push_back('}');
}

bool FlushChunk(std::ofstream& file, std::string& buf) {
  if (buf.empty()) {
    return file.good();
  }
  file.write(buf.data(), static_cast<std::streamsize>(buf.size()));
  buf.clear();
  return file.good();
}

struct TraceSnapshot {
  std::vector<TraceEvent> events;
  std::map<std::uint32_t, std::string> threadNames;
  std::uint64_t baseNs{0};
};

TraceSnapshot CollectSortedSnapshot() {
  TraceSnapshot snap;
  {
    auto& state = *SharedState();
    const std::scoped_lock lock(state.mutex);
    snap.baseNs = state.sessionStartNs;
    snap.threadNames = state.threadNames;
    snap.events = state.retiredEvents;
    for (const auto& slot : state.activeSlots) {
      FreezeSlot(*slot);
      CopySlotEvents(*slot, snap.events);
      UnfreezeSlot(*slot);
    }
  }

  if (snap.baseNs == 0 && !snap.events.empty()) {
    snap.baseNs = snap.events.front().tsNs;
    for (const auto& ev : snap.events) {
      snap.baseNs = std::min(snap.baseNs, ev.tsNs);
    }
  }

  std::ranges::stable_sort(snap.events, [](const TraceEvent& a, const TraceEvent& b) noexcept {
    if (a.tsNs != b.tsNs) {
      return a.tsNs < b.tsNs;
    }
    return a.tid < b.tid;
  });
  return snap;
}

bool WriteSnapshotJson(const std::filesystem::path& outPath, const TraceSnapshot& snap) {
  std::error_code ec;
  if (outPath.has_parent_path()) {
    std::filesystem::create_directories(outPath.parent_path(), ec);
    if (ec) {
      return false;
    }
  }

  std::ofstream file(outPath, std::ios::binary | std::ios::trunc);
  if (!file.is_open()) {
    return false;
  }

  const std::uint32_t pid = CurrentProcessId();
  std::string buf;
  buf.reserve(kJsonWriteChunkBytes + 512);
  buf += "{\"displayTimeUnit\":\"ms\",\"traceEvents\":[\n";

  bool firstEvent = true;
  for (const auto& [tid, threadName] : snap.threadNames) {
    AppendThreadMetadataEvent(buf, pid, tid, threadName, firstEvent);
    if (buf.size() >= kJsonWriteChunkBytes && !FlushChunk(file, buf)) {
      return false;
    }
  }

  for (const auto& ev : snap.events) {
    AppendTraceEventJson(buf, ev, pid, snap.baseNs, firstEvent);
    if (buf.size() >= kJsonWriteChunkBytes && !FlushChunk(file, buf)) {
      return false;
    }
  }

  buf += "\n]}\n";
  if (!FlushChunk(file, buf)) {
    return false;
  }
  file.flush();
  return file.good();
}

}  // namespace

std::uint64_t TraceRecorder::NowNs() noexcept {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

bool TraceRecorder::IsActive() noexcept { return ActiveFlag().load(std::memory_order_acquire); }

std::uint32_t TraceRecorder::CurrentThreadId() { return GetThreadAnchor().tid; }

void TraceRecorder::SetThreadName(const char* name) {
  if (name == nullptr) {
    return;
  }
  const std::uint32_t tid = CurrentThreadId();
  auto& state = *SharedState();
  const std::scoped_lock lock(state.mutex);
  state.threadNames[tid] = name;
}

void TraceRecorder::BeginSession(const std::size_t ringCapacityPerThread) {
  auto& state = *SharedState();
  const std::scoped_lock lock(state.mutex);
  ActiveFlag().store(false, std::memory_order_release);
  for (const auto& slot : state.activeSlots) {
    FreezeSlot(*slot);
  }
  state.activeSlots.clear();
  state.retiredEvents.clear();
  state.ringCapacity = NormalizeRingCapacity(ringCapacityPerThread);
  state.sessionStartNs = NowNs();
  state.sessionGen.fetch_add(1, std::memory_order_acq_rel);
  ActiveFlag().store(true, std::memory_order_release);
}

void TraceRecorder::EndSession() {
  ActiveFlag().store(false, std::memory_order_release);
  auto& state = *SharedState();
  const std::scoped_lock lock(state.mutex);
  for (const auto& slot : state.activeSlots) {
    FreezeSlot(*slot);
    CopySlotEvents(*slot, state.retiredEvents);
    slot->writeCount = 0;
  }
  // Leave ended session slots frozen; any future BeginSession() advances sessionGen
  // so threads allocate fresh unfrozen slots cleanly.
  state.activeSlots.clear();
}

void TraceRecorder::Reset() {
  ActiveFlag().store(false, std::memory_order_release);
  auto& state = *SharedState();
  const std::scoped_lock lock(state.mutex);
  for (const auto& slot : state.activeSlots) {
    FreezeSlot(*slot);
    slot->writeCount = 0;
  }
  state.activeSlots.clear();
  state.retiredEvents.clear();
  state.threadNames.clear();
  state.sessionStartNs = 0;
  state.sessionGen.fetch_add(1, std::memory_order_acq_rel);
}

void TraceRecorder::RecordComplete(const char* name, const char* cat, const std::uint64_t tsNs,
                                   const std::uint64_t durNs, const std::uint32_t tid) noexcept {
  RecordEvent(name, cat, tsNs, durNs, tid, 'X', 0);
}

void TraceRecorder::RecordCounter(const char* name, const char* cat, const std::uint64_t tsNs,
                                  const std::int64_t counterVal, const std::uint32_t tid) noexcept {
  RecordEvent(name, cat, tsNs, 0, tid, 'C', counterVal);
}

void TraceRecorder::RecordEvent(const char* name, const char* cat, const std::uint64_t tsNs, const std::uint64_t durNs,
                                const std::uint32_t tid, const char ph, const std::int64_t counterVal) noexcept {
  if (!ActiveFlag().load(std::memory_order_acquire)) {
    return;
  }

  ThreadSlot* slot = nullptr;
  try {
    auto& state = *SharedState();
    auto& anchor = GetThreadAnchor();
    const std::uint64_t gen = state.sessionGen.load(std::memory_order_acquire);
    slot = EnsureActiveThreadSlot(state, anchor, gen);
  } catch (...) {
    return;
  }
  if (slot == nullptr) {
    return;
  }

  const std::uint32_t prev = slot->gate.fetch_add(kWritingInc, std::memory_order_acquire);
  if ((prev & kFrozenMask) != 0U) {
    slot->gate.fetch_sub(kWritingInc, std::memory_order_release);
    return;
  }

  const std::size_t idx = static_cast<std::size_t>(slot->writeCount) & slot->mask;
  TraceEvent& ev = slot->ring[idx];
  ev.tsNs = tsNs;
  ev.durNs = durNs;
  ev.counterVal = counterVal;
  ev.tid = (tid != 0U) ? tid : slot->tid;
  ev.ph = ph;
  CopyTruncated(ev.cat, (cat != nullptr && cat[0] != '\0') ? cat : "profile");
  CopyTruncated(ev.name, (name != nullptr && name[0] != '\0') ? name : "unnamed");
  ++slot->writeCount;

  slot->gate.fetch_sub(kWritingInc, std::memory_order_release);
}

std::size_t TraceRecorder::BufferedEventCount() {
  auto& state = *SharedState();
  const std::scoped_lock lock(state.mutex);
  std::size_t total = state.retiredEvents.size();
  for (const auto& slot : state.activeSlots) {
    FreezeSlot(*slot);
    total += static_cast<std::size_t>(std::min<std::uint64_t>(slot->writeCount, slot->ring.size()));
    UnfreezeSlot(*slot);
  }
  return total;
}

bool TraceRecorder::DumpJson(const std::string& path) {
  if (path.empty()) {
    return false;
  }
  const TraceSnapshot snap = CollectSortedSnapshot();
  return WriteSnapshotJson(octarine::Utf8Path(path), snap);
}

}  // namespace octarine

#endif  // OCTARINE_PROFILING
