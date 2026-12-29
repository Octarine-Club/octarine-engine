#include "General/LuaProfiler.h"

#ifdef OCTARINE_PROFILING

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
#include <sol/sol.hpp>
#include <sstream>
#include <utility>

#include "General/EnvVar.h"
#include "General/Logger.h"
#include "General/Utf8Path.h"

namespace octarine {

namespace {

[[nodiscard]] bool IsTruthyEnvValue(const std::string_view raw) noexcept {
  if (raw == "1") {
    return true;
  }
  if (raw.size() == 4) {
    return std::tolower(static_cast<unsigned char>(raw[0])) == 't' &&
           std::tolower(static_cast<unsigned char>(raw[1])) == 'r' &&
           std::tolower(static_cast<unsigned char>(raw[2])) == 'u' &&
           std::tolower(static_cast<unsigned char>(raw[3])) == 'e';
  }
  return false;
}

[[nodiscard]] bool IsFalsyEnvValue(const std::string_view raw) noexcept {
  if (raw == "0") {
    return true;
  }
  if (raw.size() == 5) {
    return std::tolower(static_cast<unsigned char>(raw[0])) == 'f' &&
           std::tolower(static_cast<unsigned char>(raw[1])) == 'a' &&
           std::tolower(static_cast<unsigned char>(raw[2])) == 'l' &&
           std::tolower(static_cast<unsigned char>(raw[3])) == 's' &&
           std::tolower(static_cast<unsigned char>(raw[4])) == 'e';
  }
  return false;
}

[[nodiscard]] std::uint64_t ReadLuaMemoryBytes(lua_State* L) noexcept {
  if (L == nullptr) {
    return 0ULL;
  }
  const int kb = lua_gc(L, LUA_GCCOUNT);
  const int remBytes = lua_gc(L, LUA_GCCOUNTB);
  if (kb < 0 || remBytes < 0) {
    return 0ULL;
  }
  return static_cast<std::uint64_t>(kb) * 1024ULL + static_cast<std::uint64_t>(remBytes);
}

void UpdateAtomicMax(std::atomic<std::uint64_t>& target, const std::uint64_t value) noexcept {
  std::uint64_t current = target.load(std::memory_order_relaxed);
  while (value > current && !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
  }
}

void WriteJsonEscaped(std::ostream& out, const std::string_view text) {
  out << '"';
  for (const char ch : text) {
    switch (ch) {
      case '"':
        out << "\\\"";
        break;
      case '\\':
        out << "\\\\";
        break;
      case '\b':
        out << "\\b";
        break;
      case '\f':
        out << "\\f";
        break;
      case '\n':
        out << "\\n";
        break;
      case '\r':
        out << "\\r";
        break;
      case '\t':
        out << "\\t";
        break;
      default: {
        const auto uch = static_cast<unsigned char>(ch);
        if (uch < 0x20U) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(uch));
          out << buf;
        } else {
          out << ch;
        }
        break;
      }
    }
  }
  out << '"';
}

[[nodiscard]] double NsToMs(const std::uint64_t ns) noexcept { return static_cast<double>(ns) / 1'000'000.0; }
[[nodiscard]] double NsToUs(const std::uint64_t ns) noexcept { return static_cast<double>(ns) / 1'000.0; }
[[nodiscard]] double BytesToKb(const std::uint64_t bytes) noexcept { return static_cast<double>(bytes) / 1024.0; }
[[nodiscard]] double SignedBytesToKb(const std::int64_t bytes) noexcept { return static_cast<double>(bytes) / 1024.0; }

void WriteSolArrayJson(std::ostream& out, const std::vector<LuaProfiler::SolBindingStats>& items,
                       const double frameDiv) {
  out << "[\n";
  for (std::size_t i = 0; i < items.size(); ++i) {
    const auto& s = items[i];
    const double callsPerFrame = static_cast<double>(s.calls) / frameDiv;
    out << "    {\"name\": ";
    WriteJsonEscaped(out, s.name);
    out << ", \"calls\": " << s.calls << ", \"calls_per_frame\": " << callsPerFrame << ", \"total_ns\": " << s.totalNs
        << ", \"total_ms\": " << NsToMs(s.totalNs) << ", \"avg_us\": " << s.AvgUs()
        << ", \"max_us\": " << NsToUs(s.maxNs) << ", \"max_frame_calls\": " << s.maxFrameCalls
        << ", \"max_frame_us\": " << NsToUs(s.maxFrameTotalNs) << "}";
    if (i + 1 < items.size()) {
      out << ",";
    }
    out << "\n";
  }
  out << "  ]";
}

void WriteScriptsJson(std::ostream& out, const std::vector<LuaProfiler::ScriptStats>& scripts, const double frameDiv) {
  out << "[\n";
  for (std::size_t i = 0; i < scripts.size(); ++i) {
    const auto& s = scripts[i];
    out << "    {\"name\": ";
    WriteJsonEscaped(out, s.name);
    out << ", \"callback\": ";
    WriteJsonEscaped(out, s.callback);
    out << ", \"calls\": " << s.calls << ", \"total_ns\": " << s.totalNs << ", \"total_ms\": " << NsToMs(s.totalNs)
        << ", \"self_ns\": " << s.selfNs << ", \"self_ms\": " << NsToMs(s.selfNs) << ", \"max_ns\": " << s.maxNs
        << ", \"max_us\": " << NsToUs(s.maxNs) << ", \"avg_us\": " << s.AvgUs()
        << ", \"frames_active\": " << s.framesActive << ", \"avg_per_frame_us\": " << (NsToUs(s.totalNs) / frameDiv)
        << ", \"last_frame_us\": " << NsToUs(s.lastFrameTotalNs)
        << ", \"last_frame_self_us\": " << NsToUs(s.lastFrameSelfNs)
        << ", \"max_frame_us\": " << NsToUs(s.maxFrameTotalNs) << "}";
    if (i + 1 < scripts.size()) {
      out << ",";
    }
    out << "\n";
  }
  out << "  ]";
}

void WriteScopesJson(std::ostream& out, const std::vector<LuaProfiler::ScopeStats>& scopes, const double frameDiv) {
  out << "[\n";
  for (std::size_t i = 0; i < scopes.size(); ++i) {
    const auto& s = scopes[i];
    out << "    {\"name\": ";
    WriteJsonEscaped(out, s.name);
    out << ", \"calls\": " << s.calls << ", \"total_ns\": " << s.totalNs << ", \"total_ms\": " << NsToMs(s.totalNs)
        << ", \"self_ns\": " << s.selfNs << ", \"self_ms\": " << NsToMs(s.selfNs) << ", \"max_ns\": " << s.maxNs
        << ", \"max_us\": " << NsToUs(s.maxNs) << ", \"avg_us\": " << s.AvgUs() << ", \"max_depth\": " << s.maxDepth
        << ", \"frames_active\": " << s.framesActive << ", \"avg_per_frame_us\": " << (NsToUs(s.totalNs) / frameDiv)
        << ", \"last_frame_us\": " << NsToUs(s.lastFrameTotalNs) << ", \"max_frame_us\": " << NsToUs(s.maxFrameTotalNs)
        << "}";
    if (i + 1 < scopes.size()) {
      out << ",";
    }
    out << "\n";
  }
  out << "  ]";
}

[[nodiscard]] bool CompareScriptStatsDesc(const LuaProfiler::ScriptStats& a,
                                          const LuaProfiler::ScriptStats& b) noexcept {
  if (a.totalNs != b.totalNs) return a.totalNs > b.totalNs;
  if (a.calls != b.calls) return a.calls > b.calls;
  return a.name < b.name;
}

[[nodiscard]] bool CompareScopeStatsDesc(const LuaProfiler::ScopeStats& a, const LuaProfiler::ScopeStats& b) noexcept {
  if (a.totalNs != b.totalNs) return a.totalNs > b.totalNs;
  if (a.calls != b.calls) return a.calls > b.calls;
  return a.name < b.name;
}

[[nodiscard]] bool CompareSolByCallsDesc(const LuaProfiler::SolBindingStats& a,
                                         const LuaProfiler::SolBindingStats& b) noexcept {
  if (a.calls != b.calls) return a.calls > b.calls;
  if (a.totalNs != b.totalNs) return a.totalNs > b.totalNs;
  return a.name < b.name;
}

[[nodiscard]] bool CompareSolByTimeDesc(const LuaProfiler::SolBindingStats& a,
                                        const LuaProfiler::SolBindingStats& b) noexcept {
  if (a.totalNs != b.totalNs) return a.totalNs > b.totalNs;
  if (a.calls != b.calls) return a.calls > b.calls;
  return a.name < b.name;
}

}  // namespace

LuaProfiler::ScopedScriptCallback::ScopedScriptCallback(const std::string_view label, const std::uint32_t entityId,
                                                        const std::string_view callbackKind) noexcept {
  if (!LuaProfiler::IsActive()) {
    return;
  }
  try {
    LuaProfiler::Instance().BeginScriptCallback(label, entityId, callbackKind);
    active_ = true;
  } catch (...) {
    active_ = false;
  }
}

LuaProfiler::ScopedScriptCallback::ScopedScriptCallback(ScopedScriptCallback&& other) noexcept
    : active_(other.active_) {
  other.active_ = false;
}

LuaProfiler::ScopedScriptCallback::~ScopedScriptCallback() noexcept {
  if (!active_) {
    return;
  }
  try {
    LuaProfiler::Instance().EndScriptCallback();
  } catch (...) {
    std::fputs("LuaProfiler::ScopedScriptCallback destructor caught exception\n", stderr);
  }
}

LuaProfiler::ScopedSolCall::ScopedSolCall(const std::uint32_t slotId) noexcept : slotId_(slotId) {
  if (slotId_ >= kMaxSolSlots || !LuaProfiler::IsActive()) {
    return;
  }
  profiler_ = s_instance_.load(std::memory_order_acquire);
  if (profiler_ == nullptr) {
    return;
  }
  active_ = true;
  if (LuaProfiler::IsSolTimingEnabled()) {
    timed_ = true;
    startNs_ = NowMonotonicNs();
  }
}

LuaProfiler::ScopedSolCall::~ScopedSolCall() noexcept {
  if (!active_ || profiler_ == nullptr) {
    return;
  }
  std::uint64_t elapsedNs = 0ULL;
  if (timed_) {
    const std::uint64_t endNs = NowMonotonicNs();
    elapsedNs = (endNs > startNs_) ? (endNs - startNs_) : 0ULL;
  }
  profiler_->RecordSolCall(slotId_, elapsedNs);
}

LuaProfiler::ScopedLuaScope::ScopedLuaScope(const std::string_view name) noexcept : name_(name) {
  if (!LuaProfiler::IsActive()) {
    return;
  }
  try {
    LuaProfiler::Instance().BeginScope(name_);
    active_ = true;
  } catch (...) {
    active_ = false;
  }
}

LuaProfiler::ScopedLuaScope::~ScopedLuaScope() noexcept {
  if (!active_) {
    return;
  }
  try {
    LuaProfiler::Instance().EndScope(name_);
  } catch (...) {
    std::fputs("LuaProfiler::ScopedLuaScope destructor caught exception\n", stderr);
  }
}

LuaProfiler& LuaProfiler::Instance() {
  static LuaProfiler instance;
  return instance;
}

LuaProfiler::LuaProfiler() {
  active_stack_.reserve(kMaxScopeDepth + 8);
  s_instance_.store(this, std::memory_order_release);
  InitializeFromEnv();
}

void LuaProfiler::InitializeFromEnv() {
  const auto outEnv = GetEnvOpt("OCTARINE_LUA_PROFILE_OUT");
  const auto profEnv = GetEnvOpt("OCTARINE_LUA_PROFILE");
  const auto solTimingEnv = GetEnvOpt("OCTARINE_LUA_PROFILE_SOL_TIMING");

  bool shouldEnable = false;
  if (profEnv.has_value() && !profEnv->empty()) {
    shouldEnable = IsTruthyEnvValue(*profEnv);
  } else if (outEnv.has_value() && !outEnv->empty()) {
    shouldEnable = true;
  }

  if (solTimingEnv.has_value() && !solTimingEnv->empty()) {
    s_sol_timing_enabled_.store(!IsFalsyEnvValue(*solTimingEnv), std::memory_order_relaxed);
  }

  {
    std::scoped_lock lock(data_mutex_);
    output_path_ = outEnv.value_or(std::string{});
  }
  s_active_.store(shouldEnable, std::memory_order_relaxed);
}

void LuaProfiler::SetOutputPath(std::string path) {
  std::scoped_lock lock(data_mutex_);
  output_path_ = std::move(path);
}

std::string LuaProfiler::GetOutputPath() const {
  std::scoped_lock lock(data_mutex_);
  return output_path_;
}

void LuaProfiler::Reset() {
  {
    std::scoped_lock lock(data_mutex_);
    frame_count_ = 0;
    total_frame_ns_ = 0;
    mismatched_scope_pops_ = 0;
    frame_active_ = false;
    frame_start_ns_ = 0;
    frame_start_lua_bytes_ = 0;
    has_prev_frame_end_bytes_ = false;
    prev_frame_end_lua_bytes_ = 0;
    gc_stats_ = GcStats{};
    scripts_.clear();
    script_index_.clear();
    scopes_.clear();
    scope_index_.clear();
    active_stack_.clear();
    current_scope_depth_ = 0;
  }

  // Zero sol2 slot counters in place without erasing slot IDs so existing bound closures remain valid.
  const std::uint32_t count = sol_slot_count_.load(std::memory_order_acquire);
  for (std::uint32_t i = 0; i < count && i < kMaxSolSlots; ++i) {
    auto& slot = sol_slots_[i];
    slot.calls.store(0ULL, std::memory_order_relaxed);
    slot.totalNs.store(0ULL, std::memory_order_relaxed);
    slot.maxNs.store(0ULL, std::memory_order_relaxed);
    slot.frameCalls.store(0ULL, std::memory_order_relaxed);
    slot.frameTotalNs.store(0ULL, std::memory_order_relaxed);
    slot.maxFrameCalls.store(0ULL, std::memory_order_relaxed);
    slot.maxFrameTotalNs.store(0ULL, std::memory_order_relaxed);
  }
}

void LuaProfiler::BeginFrame(lua_State* L) {
  if (!IsActive()) {
    return;
  }

  const std::uint64_t nowNs = NowMonotonicNs();
  const std::uint64_t startBytes = ReadLuaMemoryBytes(L);

  std::scoped_lock lock(data_mutex_);
  frame_active_ = true;
  frame_start_ns_ = nowNs;
  frame_start_lua_bytes_ = startBytes;
  gc_stats_.peakLuaBytes = std::max(gc_stats_.peakLuaBytes, startBytes);

  for (auto& entry : scripts_) {
    entry.frameCalls = 0;
    entry.frameTotalNs = 0;
    entry.frameSelfNs = 0;
  }
  for (auto& entry : scopes_) {
    entry.frameCalls = 0;
    entry.frameTotalNs = 0;
    entry.frameSelfNs = 0;
  }

  const std::uint32_t slotCount = sol_slot_count_.load(std::memory_order_acquire);
  for (std::uint32_t i = 0; i < slotCount && i < kMaxSolSlots; ++i) {
    sol_slots_[i].frameCalls.store(0ULL, std::memory_order_relaxed);
    sol_slots_[i].frameTotalNs.store(0ULL, std::memory_order_relaxed);
  }
}

void LuaProfiler::UpdateGcStatsOnFrameEnd(const std::uint64_t endBytes, const std::uint64_t frameNs) noexcept {
  const std::uint64_t refStartBytes =
      frame_active_ ? frame_start_lua_bytes_ : (has_prev_frame_end_bytes_ ? prev_frame_end_lua_bytes_ : endBytes);
  const std::int64_t deltaBytes = static_cast<std::int64_t>(endBytes) - static_cast<std::int64_t>(refStartBytes);

  gc_stats_.lastLuaBytes = endBytes;
  gc_stats_.peakLuaBytes = std::max(gc_stats_.peakLuaBytes, endBytes);
  gc_stats_.lastFrameDeltaBytes = deltaBytes;

  if (deltaBytes < 0) {
    const auto reclaimed = static_cast<std::uint64_t>(-deltaBytes);
    ++gc_stats_.gcSweepDropFrames;
    gc_stats_.totalReclaimedBytes += reclaimed;
    gc_stats_.maxDropBytes = std::max(gc_stats_.maxDropBytes, reclaimed);
    gc_stats_.maxSweepFrameNs = std::max(gc_stats_.maxSweepFrameNs, frameNs);
  } else if (deltaBytes > 0) {
    const auto growth = static_cast<std::uint64_t>(deltaBytes);
    gc_stats_.totalGrowthBytes += growth;
    gc_stats_.maxGrowthBytes = std::max(gc_stats_.maxGrowthBytes, growth);
  }

  has_prev_frame_end_bytes_ = true;
  prev_frame_end_lua_bytes_ = endBytes;
}

void LuaProfiler::FinalizeFrameEntryStats() noexcept {
  for (auto& entry : scripts_) {
    if (entry.frameCalls > 0) {
      ++entry.stats.framesActive;
      entry.stats.lastFrameTotalNs = entry.frameTotalNs;
      entry.stats.lastFrameSelfNs = entry.frameSelfNs;
      entry.stats.maxFrameTotalNs = std::max(entry.stats.maxFrameTotalNs, entry.frameTotalNs);
      entry.frameCalls = 0;
      entry.frameTotalNs = 0;
      entry.frameSelfNs = 0;
    }
  }

  for (auto& entry : scopes_) {
    if (entry.frameCalls > 0) {
      ++entry.stats.framesActive;
      entry.stats.lastFrameTotalNs = entry.frameTotalNs;
      entry.stats.maxFrameTotalNs = std::max(entry.stats.maxFrameTotalNs, entry.frameTotalNs);
      entry.frameCalls = 0;
      entry.frameTotalNs = 0;
      entry.frameSelfNs = 0;
    }
  }
}

void LuaProfiler::FinalizeFrameSolSlotStats() noexcept {
  const std::uint32_t slotCount = sol_slot_count_.load(std::memory_order_acquire);
  for (std::uint32_t i = 0; i < slotCount && i < kMaxSolSlots; ++i) {
    auto& slot = sol_slots_[i];
    const std::uint64_t fCalls = slot.frameCalls.exchange(0ULL, std::memory_order_relaxed);
    const std::uint64_t fNs = slot.frameTotalNs.exchange(0ULL, std::memory_order_relaxed);
    UpdateAtomicMax(slot.maxFrameCalls, fCalls);
    UpdateAtomicMax(slot.maxFrameTotalNs, fNs);
  }
}

void LuaProfiler::EndFrame(lua_State* L) {
  if (!IsActive()) {
    return;
  }

  const std::uint64_t nowNs = NowMonotonicNs();
  const std::uint64_t endBytes = ReadLuaMemoryBytes(L);

  std::scoped_lock lock(data_mutex_);
  if (!active_stack_.empty()) {
    mismatched_scope_pops_ += active_stack_.size();
    UnwindScopesTo(0, nowNs);
  }

  const std::uint64_t frameNs = (frame_active_ && nowNs >= frame_start_ns_) ? (nowNs - frame_start_ns_) : 0ULL;
  ++frame_count_;
  total_frame_ns_ += frameNs;

  UpdateGcStatsOnFrameEnd(endBytes, frameNs);
  frame_active_ = false;
  FinalizeFrameEntryStats();
  FinalizeFrameSolSlotStats();
}

std::uint32_t LuaProfiler::GetOrCreateScopeEntry(const std::string_view name) {
  const std::string_view effectiveName = name.empty() ? std::string_view("<unnamed>") : name;
  if (const auto it = scope_index_.find(effectiveName); it != scope_index_.end()) {
    return it->second;
  }
  const auto idx = static_cast<std::uint32_t>(scopes_.size());
  ScopeEntry entry{};
  entry.stats.name = std::string(effectiveName);
  scopes_.push_back(std::move(entry));
  scope_index_.emplace(scopes_.back().stats.name, idx);
  return idx;
}

std::uint32_t LuaProfiler::GetOrCreateScriptEntry(const std::string_view label, const std::uint32_t entityId,
                                                  const std::string_view callbackKind) {
  const std::string_view cb = callbackKind.empty() ? std::string_view("update") : callbackKind;
  std::string fallbackName;
  std::string_view baseName = label;
  if (baseName.empty()) {
    fallbackName = "entity#" + std::to_string(entityId);
    baseName = fallbackName;
  }

  // Format key into stack buffer when short to avoid per-call heap allocation on steady-state scripts.
  std::array<char, 256> stackKey{};
  const std::size_t keyLen = baseName.size() + 1U + cb.size();
  std::string heapKey;
  std::string_view keyView;
  if (keyLen <= stackKey.size()) {
    std::ranges::copy(baseName, stackKey.begin());
    stackKey[baseName.size()] = ':';
    std::ranges::copy(cb, stackKey.begin() + static_cast<std::ptrdiff_t>(baseName.size() + 1U));
    keyView = std::string_view(stackKey.data(), keyLen);
  } else {
    heapKey.reserve(keyLen);
    heapKey.append(baseName);
    heapKey.push_back(':');
    heapKey.append(cb);
    keyView = heapKey;
  }

  if (const auto it = script_index_.find(keyView); it != script_index_.end()) {
    return it->second;
  }

  const auto idx = static_cast<std::uint32_t>(scripts_.size());
  ScriptEntry entry{};
  entry.stats.name = std::string(baseName);
  entry.stats.callback = std::string(cb);
  scripts_.push_back(std::move(entry));
  script_index_.emplace(std::string(keyView), idx);
  return idx;
}

void LuaProfiler::BeginScope(const std::string_view name) {
  if (!IsActive()) {
    return;
  }
  const std::uint64_t nowNs = NowMonotonicNs();
  std::scoped_lock lock(data_mutex_);
  if (active_stack_.size() >= kMaxScopeDepth) {
    return;
  }
  const std::uint32_t idx = GetOrCreateScopeEntry(name);
  ++current_scope_depth_;
  active_stack_.push_back(ActiveFrame{
      .kind = StackFrameKind::Scope,
      .entryIdx = idx,
      .depth = current_scope_depth_,
      .startNs = nowNs,
      .childNs = 0ULL,
  });
}

bool LuaProfiler::HasRecursiveScopeAncestor(const std::uint32_t entryIdx) const noexcept {
  return std::ranges::any_of(active_stack_, [entryIdx](const ActiveFrame& ancestor) noexcept {
    return ancestor.kind == StackFrameKind::Scope && ancestor.entryIdx == entryIdx;
  });
}

void LuaProfiler::RecordScopePop(const ActiveFrame& frame, const std::uint64_t elapsedNs,
                                 const std::uint64_t selfNs) noexcept {
  if (current_scope_depth_ > 0) {
    --current_scope_depth_;
  }
  if (frame.entryIdx >= scopes_.size()) {
    return;
  }
  auto& entry = scopes_[frame.entryIdx];
  ++entry.stats.calls;
  if (!HasRecursiveScopeAncestor(frame.entryIdx)) {
    entry.stats.totalNs += elapsedNs;
    entry.frameTotalNs += elapsedNs;
  }
  entry.stats.selfNs += selfNs;
  entry.stats.maxNs = std::max(entry.stats.maxNs, elapsedNs);
  entry.stats.maxDepth = std::max(entry.stats.maxDepth, frame.depth);
  ++entry.frameCalls;
  entry.frameSelfNs += selfNs;
}

void LuaProfiler::RecordScriptPop(const ActiveFrame& frame, const std::uint64_t elapsedNs,
                                  const std::uint64_t selfNs) noexcept {
  if (frame.entryIdx >= scripts_.size()) {
    return;
  }
  auto& entry = scripts_[frame.entryIdx];
  ++entry.stats.calls;
  entry.stats.totalNs += elapsedNs;
  entry.stats.selfNs += selfNs;
  entry.stats.maxNs = std::max(entry.stats.maxNs, elapsedNs);
  ++entry.frameCalls;
  entry.frameTotalNs += elapsedNs;
  entry.frameSelfNs += selfNs;
}

void LuaProfiler::PopFrameAt(const std::size_t stackIndex, const std::uint64_t nowNs) {
  const ActiveFrame frame = active_stack_[stackIndex];
  const std::uint64_t elapsedNs = (nowNs > frame.startNs) ? (nowNs - frame.startNs) : 0ULL;
  const std::uint64_t selfNs = (elapsedNs > frame.childNs) ? (elapsedNs - frame.childNs) : 0ULL;

  active_stack_.pop_back();
  if (!active_stack_.empty()) {
    active_stack_.back().childNs += elapsedNs;
  }

  if (frame.kind == StackFrameKind::Scope) {
    RecordScopePop(frame, elapsedNs, selfNs);
  } else {
    RecordScriptPop(frame, elapsedNs, selfNs);
  }
}

void LuaProfiler::UnwindScopesTo(const std::size_t targetSize, const std::uint64_t nowNs) {
  while (active_stack_.size() > targetSize) {
    PopFrameAt(active_stack_.size() - 1U, nowNs);
  }
}

void LuaProfiler::EndScope(const std::string_view name) {
  if (!IsActive()) {
    return;
  }
  const std::uint64_t nowNs = NowMonotonicNs();
  std::scoped_lock lock(data_mutex_);
  if (active_stack_.empty()) {
    ++mismatched_scope_pops_;
    return;
  }

  const auto& top = active_stack_.back();
  if (top.kind == StackFrameKind::Scope) {
    if (name.empty() || (top.entryIdx < scopes_.size() && scopes_[top.entryIdx].stats.name == name)) {
      PopFrameAt(active_stack_.size() - 1U, nowNs);
      return;
    }
  }

  // Search downward for a matching open scope without crossing an enclosing script callback boundary.
  std::size_t matchIdx = active_stack_.size();
  for (std::size_t i = active_stack_.size(); i > 0; --i) {
    const auto& frame = active_stack_[i - 1U];
    if (frame.kind == StackFrameKind::Script) {
      break;
    }
    if (name.empty() || (frame.entryIdx < scopes_.size() && scopes_[frame.entryIdx].stats.name == name)) {
      matchIdx = i - 1U;
      break;
    }
  }

  if (matchIdx == active_stack_.size()) {
    ++mismatched_scope_pops_;
    return;
  }

  mismatched_scope_pops_ += (active_stack_.size() - 1U - matchIdx);
  UnwindScopesTo(matchIdx, nowNs);
}

void LuaProfiler::BeginScriptCallback(const std::string_view label, const std::uint32_t entityId,
                                      const std::string_view callbackKind) {
  if (!IsActive()) {
    return;
  }
  const std::uint64_t nowNs = NowMonotonicNs();
  std::scoped_lock lock(data_mutex_);
  if (active_stack_.size() >= kMaxScopeDepth + 8U) {
    return;
  }
  const std::uint32_t idx = GetOrCreateScriptEntry(label, entityId, callbackKind);
  active_stack_.push_back(ActiveFrame{
      .kind = StackFrameKind::Script,
      .entryIdx = idx,
      .depth = 0,
      .startNs = nowNs,
      .childNs = 0ULL,
  });
}

void LuaProfiler::EndScriptCallback() {
  if (!IsActive()) {
    return;
  }
  const std::uint64_t nowNs = NowMonotonicNs();
  std::scoped_lock lock(data_mutex_);

  // Find the nearest open script frame and unwind any unclosed Lua scopes inside it first.
  std::size_t scriptIdx = active_stack_.size();
  for (std::size_t i = active_stack_.size(); i > 0; --i) {
    if (active_stack_[i - 1U].kind == StackFrameKind::Script) {
      scriptIdx = i - 1U;
      break;
    }
  }
  if (scriptIdx == active_stack_.size()) {
    return;
  }
  if (scriptIdx + 1U < active_stack_.size()) {
    mismatched_scope_pops_ += (active_stack_.size() - 1U - scriptIdx);
  }
  UnwindScopesTo(scriptIdx, nowNs);
}

std::uint32_t LuaProfiler::RegisterSolSlot(const std::string_view qualifiedName) {
  if (qualifiedName.empty()) {
    return kInvalidSolSlot;
  }
  std::scoped_lock lock(sol_reg_mutex_);
  if (const auto it = sol_name_to_slot_.find(qualifiedName); it != sol_name_to_slot_.end()) {
    return it->second;
  }
  const std::uint32_t nextSlot = sol_slot_count_.load(std::memory_order_relaxed);
  if (nextSlot >= kMaxSolSlots) {
    return kInvalidSolSlot;
  }
  sol_slot_names_[nextSlot] = std::string(qualifiedName);
  sol_name_to_slot_.emplace(sol_slot_names_[nextSlot], nextSlot);
  sol_slot_count_.store(nextSlot + 1U, std::memory_order_release);
  return nextSlot;
}

void LuaProfiler::RecordSolCall(const std::uint32_t slotId, const std::uint64_t elapsedNs) noexcept {
  if (slotId >= kMaxSolSlots) {
    return;
  }
  auto& slot = sol_slots_[slotId];
  slot.calls.fetch_add(1ULL, std::memory_order_relaxed);
  slot.frameCalls.fetch_add(1ULL, std::memory_order_relaxed);
  if (elapsedNs > 0ULL) {
    slot.totalNs.fetch_add(elapsedNs, std::memory_order_relaxed);
    slot.frameTotalNs.fetch_add(elapsedNs, std::memory_order_relaxed);
    UpdateAtomicMax(slot.maxNs, elapsedNs);
  }
}

void LuaProfiler::RecordSolCallFast(const std::uint32_t slotId, const std::uint64_t elapsedNs) noexcept {
  if (auto* profiler = s_instance_.load(std::memory_order_acquire); profiler != nullptr) {
    profiler->RecordSolCall(slotId, elapsedNs);
  }
}

bool LuaProfiler::HasRecordedData() const {
  {
    std::scoped_lock lock(data_mutex_);
    if (frame_count_ > 0 || !scripts_.empty() || !scopes_.empty()) {
      return true;
    }
  }
  const std::uint32_t slotCount = sol_slot_count_.load(std::memory_order_acquire);
  for (std::uint32_t i = 0; i < slotCount && i < kMaxSolSlots; ++i) {
    if (sol_slots_[i].calls.load(std::memory_order_relaxed) > 0ULL) {
      return true;
    }
  }
  return false;
}

std::vector<LuaProfiler::SolBindingStats> LuaProfiler::CollectActiveSolBindings() const {
  std::vector<SolBindingStats> activeSol;
  std::scoped_lock regLock(sol_reg_mutex_);
  const std::uint32_t slotCount = sol_slot_count_.load(std::memory_order_acquire);
  activeSol.reserve(slotCount);
  for (std::uint32_t i = 0; i < slotCount && i < kMaxSolSlots; ++i) {
    const auto& slot = sol_slots_[i];
    const std::uint64_t calls = slot.calls.load(std::memory_order_relaxed);
    if (calls == 0ULL) {
      continue;
    }
    SolBindingStats st{};
    st.name = sol_slot_names_[i];
    st.slotId = i;
    st.calls = calls;
    st.totalNs = slot.totalNs.load(std::memory_order_relaxed);
    st.maxNs = slot.maxNs.load(std::memory_order_relaxed);
    st.maxFrameCalls =
        std::max(slot.maxFrameCalls.load(std::memory_order_relaxed), slot.frameCalls.load(std::memory_order_relaxed));
    st.maxFrameTotalNs = std::max(slot.maxFrameTotalNs.load(std::memory_order_relaxed),
                                  slot.frameTotalNs.load(std::memory_order_relaxed));
    activeSol.push_back(std::move(st));
  }
  return activeSol;
}

LuaProfiler::Snapshot LuaProfiler::CaptureSnapshot(const std::size_t topSolLimit) const {
  Snapshot snap{};
  {
    std::scoped_lock lock(data_mutex_);
    snap.frameCount = frame_count_;
    snap.totalFrameNs = total_frame_ns_;
    snap.mismatchedScopePops = mismatched_scope_pops_;
    snap.gc = gc_stats_;

    snap.scripts.reserve(scripts_.size());
    for (const auto& entry : scripts_) {
      snap.scripts.push_back(entry.stats);
    }

    snap.scopes.reserve(scopes_.size());
    for (const auto& entry : scopes_) {
      snap.scopes.push_back(entry.stats);
    }
  }

  std::ranges::sort(snap.scripts, CompareScriptStatsDesc);
  std::ranges::sort(snap.scopes, CompareScopeStatsDesc);

  std::vector<SolBindingStats> activeSol = CollectActiveSolBindings();
  snap.topSolByCalls = activeSol;
  std::ranges::sort(snap.topSolByCalls, CompareSolByCallsDesc);
  if (topSolLimit > 0 && snap.topSolByCalls.size() > topSolLimit) {
    snap.topSolByCalls.resize(topSolLimit);
  }

  snap.topSolByTime = std::move(activeSol);
  std::ranges::sort(snap.topSolByTime, CompareSolByTimeDesc);
  if (topSolLimit > 0 && snap.topSolByTime.size() > topSolLimit) {
    snap.topSolByTime.resize(topSolLimit);
  }

  return snap;
}

std::string LuaProfiler::FormatJson(const std::size_t topSolLimit) const {
  const Snapshot snap = CaptureSnapshot(topSolLimit);
  const double frameDiv = snap.frameCount > 0 ? static_cast<double>(snap.frameCount) : 1.0;

  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << std::fixed << std::setprecision(3);
  out << "{\n";
  out << "  \"schema_version\": 1,\n";
  out << "  \"frames\": " << snap.frameCount << ",\n";
  out << "  \"total_frame_ms\": " << NsToMs(snap.totalFrameNs) << ",\n";
  out << "  \"mismatched_scope_pops\": " << snap.mismatchedScopePops << ",\n";
  out << "  \"gc\": {\n";
  out << "    \"peak_lua_kb\": " << BytesToKb(snap.gc.peakLuaBytes) << ",\n";
  out << "    \"last_lua_kb\": " << BytesToKb(snap.gc.lastLuaBytes) << ",\n";
  out << "    \"last_frame_delta_kb\": " << SignedBytesToKb(snap.gc.lastFrameDeltaBytes) << ",\n";
  out << "    \"sweep_drop_frames\": " << snap.gc.gcSweepDropFrames << ",\n";
  out << "    \"total_reclaimed_kb\": " << BytesToKb(snap.gc.totalReclaimedBytes) << ",\n";
  out << "    \"max_drop_kb\": " << BytesToKb(snap.gc.maxDropBytes) << ",\n";
  out << "    \"total_growth_kb\": " << BytesToKb(snap.gc.totalGrowthBytes) << ",\n";
  out << "    \"max_growth_kb\": " << BytesToKb(snap.gc.maxGrowthBytes) << ",\n";
  out << "    \"max_sweep_frame_ms\": " << NsToMs(snap.gc.maxSweepFrameNs) << "\n";
  out << "  },\n";
  out << "  \"scripts\": ";
  WriteScriptsJson(out, snap.scripts, frameDiv);
  out << ",\n";
  out << "  \"scopes\": ";
  WriteScopesJson(out, snap.scopes, frameDiv);
  out << ",\n";
  out << "  \"top_sol_by_calls\": ";
  WriteSolArrayJson(out, snap.topSolByCalls, frameDiv);
  out << ",\n";
  out << "  \"top_sol_by_time\": ";
  WriteSolArrayJson(out, snap.topSolByTime, frameDiv);
  out << "\n}\n";
  return out.str();
}

std::string LuaProfiler::FormatSummary(const std::size_t topSolLimit) const {
  const Snapshot snap = CaptureSnapshot(topSolLimit);
  const double frameDiv = snap.frameCount > 0 ? static_cast<double>(snap.frameCount) : 1.0;

  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << std::fixed << std::setprecision(2);
  out << "=== LuaProfiler Summary (" << snap.frameCount << " frames, total=" << NsToMs(snap.totalFrameNs)
      << " ms, mismatched_pops=" << snap.mismatchedScopePops << ") ===\n";
  out << "GC: peak=" << BytesToKb(snap.gc.peakLuaBytes) << " KiB, last=" << BytesToKb(snap.gc.lastLuaBytes)
      << " KiB, sweep_drops=" << snap.gc.gcSweepDropFrames << ", reclaimed=" << BytesToKb(snap.gc.totalReclaimedBytes)
      << " KiB, max_drop=" << BytesToKb(snap.gc.maxDropBytes)
      << " KiB, max_sweep_frame=" << NsToMs(snap.gc.maxSweepFrameNs) << " ms\n";

  if (!snap.scripts.empty()) {
    out << "Scripts (" << snap.scripts.size() << "):\n";
    for (const auto& s : snap.scripts) {
      out << "  " << s.name << ":" << s.callback << " calls=" << s.calls << " total=" << NsToMs(s.totalNs)
          << "ms self=" << NsToMs(s.selfNs) << "ms avg=" << s.AvgUs() << "us max=" << NsToUs(s.maxNs)
          << "us per_frame=" << (NsToUs(s.totalNs) / frameDiv) << "us\n";
    }
  }

  if (!snap.scopes.empty()) {
    out << "Scopes (" << snap.scopes.size() << "):\n";
    for (const auto& s : snap.scopes) {
      out << "  " << s.name << " calls=" << s.calls << " total=" << NsToMs(s.totalNs) << "ms self=" << NsToMs(s.selfNs)
          << "ms avg=" << s.AvgUs() << "us max=" << NsToUs(s.maxNs) << "us depth=" << s.maxDepth << "\n";
    }
  }

  if (!snap.topSolByCalls.empty()) {
    out << "Top Sol2 Bindings by Calls (top " << snap.topSolByCalls.size() << "):\n";
    for (const auto& s : snap.topSolByCalls) {
      out << "  " << s.name << " calls=" << s.calls << " (" << (static_cast<double>(s.calls) / frameDiv)
          << "/frame) total=" << NsToMs(s.totalNs) << "ms avg=" << s.AvgUs() << "us max=" << NsToUs(s.maxNs) << "us\n";
    }
  }

  return out.str();
}

bool LuaProfiler::DumpJson(const std::string& path, const std::size_t topSolLimit) const {
  if (path.empty()) {
    return false;
  }
  const std::filesystem::path outPath = octarine::Utf8Path(path);
  const std::filesystem::path parent = outPath.parent_path();
  if (!parent.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
  }
  const std::string json = FormatJson(topSolLimit);
  std::ofstream file(outPath, std::ios::binary | std::ios::trunc);
  if (!file.is_open()) {
    Logger::Warn("LuaProfiler: failed to open output path '" + path + "'");
    return false;
  }
  file.write(json.data(), static_cast<std::streamsize>(json.size()));
  file.flush();
  return static_cast<bool>(file);
}

void LuaProfiler::DumpOnShutdown() const {
  if (!IsActive() && !HasRecordedData()) {
    return;
  }
  const std::string outPath = GetOutputPath();
  if (!outPath.empty()) {
    if (DumpJson(outPath)) {
      Logger::Info("LuaProfiler: wrote JSON profile to " + outPath);
    }
  }
  Logger::Info(FormatSummary());
}

}  // namespace octarine

#endif  // OCTARINE_PROFILING
