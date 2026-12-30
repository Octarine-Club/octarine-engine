#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct lua_State;

namespace octarine {

// Monotonic high-resolution steady clock timestamp in nanoseconds.
// Always available regardless of OCTARINE_PROFILING.
[[nodiscard]] inline std::uint64_t NowMonotonicNs() noexcept {
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
  return ns > 0 ? static_cast<std::uint64_t>(ns) : 0ULL;
}

#ifdef OCTARINE_PROFILING

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)  // Structure padded due to alignas(64) SolSlotCounters cache-line alignment.
#endif

class LuaProfiler {
 public:
  static constexpr std::size_t kMaxSolSlots = 2048;
  static constexpr std::uint32_t kInvalidSolSlot = 0xFFFFFFFFU;
  static constexpr std::size_t kMaxScopeDepth = 64;
  static constexpr std::size_t kDefaultTopSolLimit = 25;

  struct ScriptStats {
    std::string name;
    std::string callback;
    std::uint64_t calls = 0;
    std::uint64_t totalNs = 0;
    std::uint64_t selfNs = 0;
    std::uint64_t maxNs = 0;
    std::uint64_t framesActive = 0;
    std::uint64_t lastFrameTotalNs = 0;
    std::uint64_t lastFrameSelfNs = 0;
    std::uint64_t maxFrameTotalNs = 0;

    [[nodiscard]] double AvgUs() const noexcept {
      return calls > 0 ? (static_cast<double>(totalNs) / static_cast<double>(calls)) / 1000.0 : 0.0;
    }
  };

  struct ScopeStats {
    std::string name;
    std::uint64_t calls = 0;
    std::uint64_t totalNs = 0;
    std::uint64_t selfNs = 0;
    std::uint64_t maxNs = 0;
    std::uint32_t maxDepth = 0;
    std::uint64_t framesActive = 0;
    std::uint64_t lastFrameTotalNs = 0;
    std::uint64_t maxFrameTotalNs = 0;

    [[nodiscard]] double AvgUs() const noexcept {
      return calls > 0 ? (static_cast<double>(totalNs) / static_cast<double>(calls)) / 1000.0 : 0.0;
    }
  };

  struct SolBindingStats {
    std::string name;
    std::uint32_t slotId = kInvalidSolSlot;
    std::uint64_t calls = 0;
    std::uint64_t totalNs = 0;
    std::uint64_t maxNs = 0;
    std::uint64_t maxFrameCalls = 0;
    std::uint64_t maxFrameTotalNs = 0;

    [[nodiscard]] double AvgUs() const noexcept {
      return calls > 0 ? (static_cast<double>(totalNs) / static_cast<double>(calls)) / 1000.0 : 0.0;
    }
  };

  struct GcStats {
    std::uint64_t peakLuaBytes = 0;
    std::uint64_t lastLuaBytes = 0;
    std::int64_t lastFrameDeltaBytes = 0;
    std::uint64_t gcSweepDropFrames = 0;
    std::uint64_t totalReclaimedBytes = 0;
    std::uint64_t maxDropBytes = 0;
    std::uint64_t totalGrowthBytes = 0;
    std::uint64_t maxGrowthBytes = 0;
    std::uint64_t maxSweepFrameNs = 0;
  };

  struct Snapshot {
    std::uint64_t frameCount = 0;
    std::uint64_t totalFrameNs = 0;
    std::uint64_t mismatchedScopePops = 0;
    GcStats gc;
    std::vector<ScriptStats> scripts;
    std::vector<ScopeStats> scopes;
    std::vector<SolBindingStats> topSolByCalls;
    std::vector<SolBindingStats> topSolByTime;
  };

  class ScopedScriptCallback {
   public:
    ScopedScriptCallback() noexcept = default;
    ScopedScriptCallback(std::string_view label, std::uint32_t entityId, std::string_view callbackKind) noexcept;
    ~ScopedScriptCallback() noexcept;

    ScopedScriptCallback(const ScopedScriptCallback&) = delete;
    ScopedScriptCallback& operator=(const ScopedScriptCallback&) = delete;
    ScopedScriptCallback(ScopedScriptCallback&& other) noexcept;
    ScopedScriptCallback& operator=(ScopedScriptCallback&&) = delete;

   private:
    bool active_ = false;
  };

  class ScopedSolCall {
   public:
    explicit ScopedSolCall(std::uint32_t slotId) noexcept;
    ~ScopedSolCall() noexcept;

    ScopedSolCall(const ScopedSolCall&) = delete;
    ScopedSolCall& operator=(const ScopedSolCall&) = delete;
    ScopedSolCall(ScopedSolCall&&) = delete;
    ScopedSolCall& operator=(ScopedSolCall&&) = delete;

   private:
    LuaProfiler* profiler_ = nullptr;
    std::uint32_t slotId_ = kInvalidSolSlot;
    std::uint64_t startNs_ = 0;
    bool active_ = false;
    bool timed_ = false;
  };

  class ScopedLuaScope {
   public:
    explicit ScopedLuaScope(std::string_view name) noexcept;
    ~ScopedLuaScope() noexcept;

    ScopedLuaScope(const ScopedLuaScope&) = delete;
    ScopedLuaScope& operator=(const ScopedLuaScope&) = delete;
    ScopedLuaScope(ScopedLuaScope&&) = delete;
    ScopedLuaScope& operator=(ScopedLuaScope&&) = delete;

   private:
    std::string_view name_;
    bool active_ = false;
  };

  [[nodiscard]] static constexpr bool IsCompiledIn() noexcept { return true; }
  [[nodiscard]] static LuaProfiler& Instance();
  [[nodiscard]] static bool IsActive() noexcept { return s_active_.load(std::memory_order_relaxed); }

  void InitializeFromEnv();
  void Enable(bool enabled) noexcept { s_active_.store(enabled, std::memory_order_relaxed); }
  void SetSolTimingEnabled(bool enabled) noexcept { s_sol_timing_enabled_.store(enabled, std::memory_order_relaxed); }
  [[nodiscard]] static bool IsSolTimingEnabled() noexcept {
    return s_sol_timing_enabled_.load(std::memory_order_relaxed);
  }
  void SetOutputPath(std::string path);
  [[nodiscard]] std::string GetOutputPath() const;

  void Reset();

  void BeginFrame(lua_State* L);
  void EndFrame(lua_State* L);

  void BeginScope(std::string_view name);
  void EndScope(std::string_view name = {});

  void BeginScriptCallback(std::string_view label, std::uint32_t entityId, std::string_view callbackKind);
  void EndScriptCallback();

  [[nodiscard]] std::uint32_t RegisterSolSlot(std::string_view qualifiedName);
  void RecordSolCall(std::uint32_t slotId, std::uint64_t elapsedNs) noexcept;
  static void RecordSolCallFast(std::uint32_t slotId, std::uint64_t elapsedNs) noexcept;

  [[nodiscard]] bool HasRecordedData() const;
  [[nodiscard]] Snapshot CaptureSnapshot(std::size_t topSolLimit = kDefaultTopSolLimit) const;
  [[nodiscard]] std::string FormatJson(std::size_t topSolLimit = kDefaultTopSolLimit) const;
  [[nodiscard]] std::string FormatSummary(std::size_t topSolLimit = kDefaultTopSolLimit) const;
  bool DumpJson(const std::string& path, std::size_t topSolLimit = kDefaultTopSolLimit) const;
  void DumpOnShutdown() const;

 private:
  struct StringViewHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view sv) const noexcept { return std::hash<std::string_view>{}(sv); }
  };

  struct ScriptEntry {
    ScriptStats stats;
    std::uint64_t frameCalls = 0;
    std::uint64_t frameTotalNs = 0;
    std::uint64_t frameSelfNs = 0;
  };

  struct ScopeEntry {
    ScopeStats stats;
    std::uint64_t frameCalls = 0;
    std::uint64_t frameTotalNs = 0;
    std::uint64_t frameSelfNs = 0;
  };

  enum class StackFrameKind : std::uint8_t {
    Scope = 0,
    Script = 1,
  };

  struct ActiveFrame {
    StackFrameKind kind = StackFrameKind::Scope;
    std::uint32_t entryIdx = 0;
    std::uint32_t depth = 0;
    std::uint64_t startNs = 0;
    std::uint64_t childNs = 0;
  };

  struct alignas(64) SolSlotCounters {
    std::atomic<std::uint64_t> calls{0};
    std::atomic<std::uint64_t> totalNs{0};
    std::atomic<std::uint64_t> maxNs{0};
    std::atomic<std::uint64_t> frameCalls{0};
    std::atomic<std::uint64_t> frameTotalNs{0};
    std::atomic<std::uint64_t> maxFrameCalls{0};
    std::atomic<std::uint64_t> maxFrameTotalNs{0};
  };

  LuaProfiler();

  void UpdateGcStatsOnFrameEnd(std::uint64_t endBytes, std::uint64_t frameNs) noexcept;
  void FinalizeFrameEntryStats() noexcept;
  void FinalizeFrameSolSlotStats() noexcept;
  [[nodiscard]] bool HasRecursiveScopeAncestor(std::uint32_t entryIdx) const noexcept;
  void RecordScopePop(const ActiveFrame& frame, std::uint64_t elapsedNs, std::uint64_t selfNs) noexcept;
  void RecordScriptPop(const ActiveFrame& frame, std::uint64_t elapsedNs, std::uint64_t selfNs) noexcept;
  [[nodiscard]] std::vector<SolBindingStats> CollectActiveSolBindings() const;
  void PopFrameAt(std::size_t stackIndex, std::uint64_t nowNs);
  void UnwindScopesTo(std::size_t targetSize, std::uint64_t nowNs);
  [[nodiscard]] std::uint32_t GetOrCreateScopeEntry(std::string_view name);
  [[nodiscard]] std::uint32_t GetOrCreateScriptEntry(std::string_view label, std::uint32_t entityId,
                                                     std::string_view callbackKind);

  inline static std::atomic<bool> s_active_{false};
  inline static std::atomic<bool> s_sol_timing_enabled_{true};
  inline static std::atomic<LuaProfiler*> s_instance_{nullptr};
  mutable std::mutex data_mutex_;

  std::string output_path_;
  std::uint64_t frame_count_ = 0;
  std::uint64_t total_frame_ns_ = 0;
  std::uint64_t mismatched_scope_pops_ = 0;

  bool frame_active_ = false;
  std::uint64_t frame_start_ns_ = 0;
  std::uint64_t frame_start_lua_bytes_ = 0;
  bool has_prev_frame_end_bytes_ = false;
  std::uint64_t prev_frame_end_lua_bytes_ = 0;
  GcStats gc_stats_{};

  std::vector<ScriptEntry> scripts_;
  std::unordered_map<std::string, std::uint32_t, StringViewHash, std::equal_to<>> script_index_;

  std::vector<ScopeEntry> scopes_;
  std::unordered_map<std::string, std::uint32_t, StringViewHash, std::equal_to<>> scope_index_;

  std::vector<ActiveFrame> active_stack_;
  std::uint32_t current_scope_depth_ = 0;

  mutable std::mutex sol_reg_mutex_;
  std::atomic<std::uint32_t> sol_slot_count_{0};
  std::array<SolSlotCounters, kMaxSolSlots> sol_slots_{};
  std::array<std::string, kMaxSolSlots> sol_slot_names_{};
  std::unordered_map<std::string, std::uint32_t, StringViewHash, std::equal_to<>> sol_name_to_slot_;
};

#ifdef _MSC_VER
#pragma warning(pop)
#endif

#else

class LuaProfiler {
 public:
  static constexpr std::size_t kMaxSolSlots = 0;
  static constexpr std::uint32_t kInvalidSolSlot = 0xFFFFFFFFU;
  static constexpr std::size_t kDefaultTopSolLimit = 25;

  class ScopedScriptCallback {
   public:
    ScopedScriptCallback() noexcept = default;
    ScopedScriptCallback(std::string_view /*label*/, std::uint32_t /*entityId*/,
                         std::string_view /*callbackKind*/) noexcept {}
  };

  class ScopedSolCall {
   public:
    explicit ScopedSolCall(std::uint32_t /*slotId*/) noexcept {}
  };

  class ScopedLuaScope {
   public:
    explicit ScopedLuaScope(std::string_view /*name*/) noexcept {}
  };

  [[nodiscard]] static constexpr bool IsCompiledIn() noexcept { return false; }
  [[nodiscard]] static LuaProfiler& Instance() noexcept {
    static LuaProfiler instance;
    return instance;
  }
  [[nodiscard]] static constexpr bool IsActive() noexcept { return false; }

  void InitializeFromEnv() noexcept {}
  void Enable(bool /*enabled*/) noexcept {}
  void SetSolTimingEnabled(bool /*enabled*/) noexcept {}
  [[nodiscard]] static constexpr bool IsSolTimingEnabled() noexcept { return false; }
  void SetOutputPath(const std::string& /*path*/) noexcept {}
  [[nodiscard]] std::string GetOutputPath() const {
    std::string out;
    return out;
  }

  void Reset() noexcept {}
  void BeginFrame(lua_State* /*L*/) noexcept {}
  void EndFrame(lua_State* /*L*/) noexcept {}
  void BeginScope(std::string_view /*name*/) noexcept {}
  void EndScope(std::string_view /*name*/ = {}) noexcept {}
  void BeginScriptCallback(std::string_view /*label*/, std::uint32_t /*entityId*/,
                           std::string_view /*callbackKind*/) noexcept {}
  void EndScriptCallback() noexcept {}

  [[nodiscard]] std::uint32_t RegisterSolSlot(std::string_view /*qualifiedName*/) const noexcept {
    return kInvalidSolSlot;
  }
  void RecordSolCall(std::uint32_t /*slotId*/, std::uint64_t /*elapsedNs*/) noexcept {}
  static void RecordSolCallFast(std::uint32_t /*slotId*/, std::uint64_t /*elapsedNs*/) noexcept {}

  [[nodiscard]] bool HasRecordedData() const noexcept { return false; }
  [[nodiscard]] std::string FormatJson(std::size_t /*topSolLimit*/ = kDefaultTopSolLimit) const {
    std::string out;
    return out;
  }
  [[nodiscard]] std::string FormatSummary(std::size_t /*topSolLimit*/ = kDefaultTopSolLimit) const {
    std::string out;
    return out;
  }
  [[nodiscard]] bool DumpJson(const std::string& /*path*/,
                              std::size_t /*topSolLimit*/ = kDefaultTopSolLimit) const noexcept {
    return false;
  }
  void DumpOnShutdown() const noexcept {}
};

#endif

}  // namespace octarine
