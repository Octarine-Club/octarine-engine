// Unit tests for:
//   - Multi-substep Registry system timing accumulation, flush timing accumulation, and 0-step clearing.
//   - Thread-local ProfilingAccumulator race safety (including async KDTreeCollisionSystem)
//     and lock-free Chrome Trace / Perfetto JSON TraceRecorder.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <glm/glm.hpp>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifdef OCTARINE_PROFILING
#include <nlohmann/json.hpp>
#endif

#include "Components/BoxColliderComponent.h"
#include "Components/EntityMaskComponent.h"
#include "Components/GlobalTransformComponent.h"
#include "ECS/Query.h"
#include "ECS/Registry.h"
#include "EventBus/EventBus.h"
#include "Game/EngineContext.h"
#include "General/Logger.h"
#include "General/PerfUtils.h"
#include "General/TraceRecorder.h"
#include "Systems/KDTreeCollisionSystem.h"
#include "TestHarness.h"

using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

void BusyWaitUs(const std::int64_t micros) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(micros);
  while (std::chrono::steady_clock::now() < deadline) {
    // Deterministic short spin for wall-clock timing assertions.
  }
}

void TestMultiSubstepRegistryTiming() {
  std::cout << "[TraceAndTiming: multi-substep Registry timing accumulation & 0-step clear]\n";

  Registry reg;
  Check(!reg.IsSystemTimingEnabled(), "system timing defaults to disabled");
  Check(reg.GetLastSystemTimingsNs().empty(), "disabled timing leaves timings vector empty");
  CheckEq(reg.GetLastFlushTimingNs(), std::uint64_t{0}, "disabled timing reports 0 flush ns");
  CheckEq(reg.GetLastFrameSimSteps(), std::uint32_t{0}, "disabled timing reports 0 sim steps");

  // BeginFrameSystemTimings must be a no-op when disabled.
  reg.BeginFrameSystemTimings();
  Check(reg.GetLastSystemTimingsNs().empty(), "BeginFrameSystemTimings no-op when disabled");

  int simARuns = 0;
  int simBRuns = 0;
  int presRuns = 0;

  auto simA = reg.RegisterBulkSystem([&](const ContextFacade&) {
    ++simARuns;
    BusyWaitUs(350);
  });
  auto simB = reg.RegisterBulkSystem([&](const ContextFacade& ctx) {
    ++simBRuns;
    auto* r = ctx.GetRegistry();
    // Create and immediately queue blam on every substep to exercise FlushPendingDestruction accumulation.
    for (int i = 0; i < 64; ++i) {
      const Entity e = r->CreateEntity();
      r->QueueBlamEntity(e);
    }
  });
  auto presA = reg.RegisterBulkSystem([&](const ContextFacade&) {
    ++presRuns;
    BusyWaitUs(250);
  });
  reg.SetPhase(presA, SystemPhase::Presentation);

  // Disabled fast path still executes systems without recording timings.
  reg.Update(1.0f / 60.0f);
  CheckEq(simARuns, 1, "disabled path executes simA");
  CheckEq(presRuns, 1, "disabled path executes presA");
  Check(reg.GetLastSystemTimingsNs().empty(), "disabled Update does not populate timings");
  CheckEq(reg.GetLastFrameSimSteps(), std::uint32_t{0}, "disabled Update leaves sim steps at 0");

  // Enable system timing.
  reg.SetSystemTimingEnabled(true);
  Check(reg.IsSystemTimingEnabled(), "system timing enabled");

  // --- 1-substep frame ---
  reg.BeginFrameSystemTimings();
  reg.UpdateSimulation(1.0f / 60.0f);
  reg.UpdatePresentation(1.0f / 60.0f);

  CheckEq(reg.GetLastFrameSimSteps(), std::uint32_t{1}, "1-substep frame reports simSteps == 1");
  CheckEq(reg.GetLastSystemTimingsNs().size(), reg.GetSystemCount(), "timings vector matches system count");
  const std::uint64_t simA1Step = reg.GetLastSystemTimingsNs()[simA.Id()];
  const std::uint64_t presA1Step = reg.GetLastSystemTimingsNs()[presA.Id()];
  const std::uint64_t flush1Step = reg.GetLastFlushTimingNs();
  Check(simA1Step >= 250'000ULL, "1-substep simA timing reflects ~350us work");
  Check(presA1Step >= 150'000ULL, "1-substep presA timing reflects ~250us work");
  Check(flush1Step > 0ULL, "1-substep flush timing recorded (> 0 ns)");
  CheckEq(reg.GetUserEntityCount(), std::uint64_t{0}, "queued entities flushed during 1-substep frame");

  // --- 4-substep frame ---
  reg.BeginFrameSystemTimings();
  for (int step = 0; step < 4; ++step) {
    reg.UpdateSimulation(1.0f / 60.0f);
  }
  reg.UpdatePresentation(1.0f / 60.0f);

  CheckEq(reg.GetLastFrameSimSteps(), std::uint32_t{4}, "4-substep frame reports simSteps == 4");
  const std::uint64_t simA4Steps = reg.GetLastSystemTimingsNs()[simA.Id()];
  const std::uint64_t simB4Steps = reg.GetLastSystemTimingsNs()[simB.Id()];
  const std::uint64_t presA4Steps = reg.GetLastSystemTimingsNs()[presA.Id()];
  const std::uint64_t flush4Steps = reg.GetLastFlushTimingNs();
  Check(simA4Steps >= 1'200'000ULL, "4-substep simA accumulated across all 4 substeps (>= 1.2ms vs ~1.4ms)");
  Check(simA4Steps > simA1Step * 2ULL, "4-substep simA timing strictly exceeds 2x 1-substep timing");
  Check(simB4Steps > 0ULL, "4-substep simB timing accumulated");
  Check(presA4Steps >= 150'000ULL, "4-substep presA still timed once");
  Check(flush4Steps > 0ULL, "4-substep flush timing accumulated across substeps");
  CheckEq(reg.GetUserEntityCount(), std::uint64_t{0}, "all 4 substep blam batches flushed cleanly");

  // --- 0-step frame (high-Hz frame with no simulation substeps) ---
  reg.BeginFrameSystemTimings();
  reg.UpdatePresentation(1.0f / 144.0f);

  CheckEq(reg.GetLastFrameSimSteps(), std::uint32_t{0}, "0-step frame reports simSteps == 0");
  CheckEq(reg.GetLastSystemTimingsNs()[simA.Id()], std::uint64_t{0}, "0-step frame zeroes simA (no stale timing)");
  CheckEq(reg.GetLastSystemTimingsNs()[simB.Id()], std::uint64_t{0}, "0-step frame zeroes simB (no stale timing)");
  Check(reg.GetLastSystemTimingsNs()[presA.Id()] >= 150'000ULL, "0-step frame still records presA timing");

  // --- Direct Registry::Update(dt) resets per-frame instead of accumulating forever ---
  reg.Update(1.0f / 60.0f);
  CheckEq(reg.GetLastFrameSimSteps(), std::uint32_t{1}, "direct Registry::Update reports 1 sim step");
  const std::uint64_t directFirst = reg.GetLastSystemTimingsNs()[simA.Id()];
  reg.Update(1.0f / 60.0f);
  CheckEq(reg.GetLastFrameSimSteps(), std::uint32_t{1}, "second direct Registry::Update resets to 1 sim step");
  const std::uint64_t directSecond = reg.GetLastSystemTimingsNs()[simA.Id()];
  Check(directFirst >= 250'000ULL && directSecond >= 250'000ULL, "direct Registry::Update records single-frame work");
  Check(directSecond < simA4Steps, "direct Registry::Update does not accumulate indefinitely across frames");

  // --- Disabling clears all state ---
  reg.SetSystemTimingEnabled(false);
  Check(!reg.IsSystemTimingEnabled(), "system timing disabled");
  Check(reg.GetLastSystemTimingsNs().empty(), "disabling clears system timings vector");
  CheckEq(reg.GetLastFlushTimingNs(), std::uint64_t{0}, "disabling zeroes flush timing");
  CheckEq(reg.GetLastFrameSimSteps(), std::uint32_t{0}, "disabling zeroes sim step count");
}

void TestThreadLocalProfilingAccumulator() {
  std::cout << "[TraceAndTiming: thread-local ProfilingAccumulator race safety & KDTree isolation]\n";

  PerfUtils::ProfilingAccumulator::Reset();
  PerfUtils::ProfilingAccumulator::Add("main_only_a", 1000);
  PerfUtils::ProfilingAccumulator::Add("main_only_b", 2500);

  constexpr int kWorkerCount = 8;
  constexpr int kIterations = 200;
  std::atomic<bool> startFlag{false};
  std::atomic<int> workerFailures{0};

  std::vector<std::thread> workers;
  workers.reserve(kWorkerCount);
  for (int w = 0; w < kWorkerCount; ++w) {
    workers.emplace_back([w, &startFlag, &workerFailures] {
      const std::string key = "worker_" + std::to_string(w);
      while (!startFlag.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (int iter = 0; iter < kIterations; ++iter) {
        PerfUtils::ProfilingAccumulator::Reset();
        PerfUtils::ProfilingAccumulator::Add(key, 7);
        PerfUtils::ProfilingAccumulator::Add(key, 11);
        { PerfUtils::AccumulatingScopedTimer scoped(key + "_scoped"); }
        const auto snapshot = PerfUtils::ProfilingAccumulator::GetAccumulatedTimes();
        const auto it = snapshot.find(key);
        if (it == snapshot.end() || it->second != 18 || snapshot.contains("main_only_a")) {
          workerFailures.fetch_add(1, std::memory_order_relaxed);
        }
        {
          // Exercise nested session on worker without racing with any other thread.
          PerfUtils::AggregateProfilingSession inner("worker_session_" + std::to_string(w));
          PerfUtils::ProfilingAccumulator::Add("inner_only", 3);
        }
        const auto afterInner = PerfUtils::ProfilingAccumulator::GetAccumulatedTimes();
        const auto afterIt = afterInner.find(key);
        if (afterIt == afterInner.end() || afterIt->second != 18 || afterInner.contains("inner_only")) {
          workerFailures.fetch_add(1, std::memory_order_relaxed);
        }
        PerfUtils::ProfilingAccumulator::Clear();
      }
    });
  }

  startFlag.store(true, std::memory_order_release);

  // Main thread also reads/updates its own accumulator while workers hammer Reset/Clear/Report.
  for (int iter = 0; iter < kIterations; ++iter) {
    PerfUtils::ProfilingAccumulator::Add("main_only_a", 1);
  }

  for (auto& t : workers) {
    t.join();
  }

  CheckEq(workerFailures.load(), 0, "all 8 concurrent worker threads observed isolated thread-local state");

  const auto mainTimes = PerfUtils::ProfilingAccumulator::GetAccumulatedTimes();
  CheckEq(mainTimes.size(), std::size_t{2}, "main thread accumulator contains only main-thread keys");
  CheckEq(mainTimes.at("main_only_a"), 1000LL + kIterations, "main_only_a untouched by worker Reset()/Clear()");
  CheckEq(mainTimes.at("main_only_b"), 2500LL, "main_only_b untouched by worker Reset()/Clear()");

  // Nested AggregateProfilingSession on the main thread preserves outer main-thread accumulators.
  {
    PerfUtils::AggregateProfilingSession nested("MainNestedSession");
    const auto innerInitial = PerfUtils::ProfilingAccumulator::GetAccumulatedTimes();
    Check(innerInitial.empty(), "nested AggregateProfilingSession starts with empty inner state");
    PerfUtils::ProfilingAccumulator::Add("nested_child", 99);
    const auto innerMid = PerfUtils::ProfilingAccumulator::GetAccumulatedTimes();
    CheckEq(innerMid.at("nested_child"), 99LL, "nested session tracks inner timer");
  }
  const auto afterNested = PerfUtils::ProfilingAccumulator::GetAccumulatedTimes();
  CheckEq(afterNested.size(), std::size_t{2}, "outer main-thread accumulator restored after nested session");
  CheckEq(afterNested.at("main_only_a"), 1000LL + kIterations, "main_only_a preserved across nested session");
  Check(!afterNested.contains("nested_child"), "inner session key did not leak into outer accumulator");

  // End-to-end check: async KDTreeCollisionSystem background worker never wipes main thread accumulator.
  {
    Registry reg;
    auto bus = std::make_unique<EventBus>();
    EngineContext ctx;
    ctx.eventBus = bus.get();
    reg.Set<EngineContext>(ctx);
    auto collision = reg.RegisterBulkSystem(KDTreeCollisionSystem(false));

    for (int i = 0; i < 24; ++i) {
      const Entity e = reg.CreateEntity();
      reg.AddComponent(e, GlobalTransformComponent{glm::vec2(static_cast<float>(i * 8), 0.0f), glm::vec2(1.0f), 0.0f});
      reg.AddComponent(e, BoxColliderComponent{32, 32});
      reg.AddComponent(e, EntityMaskComponent{});
    }

    PerfUtils::ProfilingAccumulator::Reset();
    PerfUtils::ProfilingAccumulator::Add("main_kdtree_sentinel", 4242);
    for (int tick = 0; tick < 8; ++tick) {
      reg.Update(1.0f / 60.0f);
      collision.Func().WaitForAsync();
    }
    const auto postCollision = PerfUtils::ProfilingAccumulator::GetAccumulatedTimes();
    Check(postCollision.contains("main_kdtree_sentinel") && postCollision.at("main_kdtree_sentinel") == 4242LL,
          "async KDTreeCollisionSystem worker never wipes main-thread ProfilingAccumulator");
  }

  PerfUtils::ProfilingAccumulator::Clear();
}

#ifdef OCTARINE_PROFILING

bool HistoryContainsPrefix(const std::vector<std::string>& history, const std::string& needle) {
  return std::ranges::any_of(history,
                             [&needle](const std::string& line) { return line.find(needle) != std::string::npos; });
}

struct TraceSchemaSummary {
  bool sawMainMeta{false};
  bool sawMainFrame{false};
  bool sawSubScope{false};
  bool sawAccumSpan{false};
  bool sawEscapedEvent{false};
  bool sawExitedWorker{false};
  bool sawCounter{false};
  bool timestampsMonotonic{true};
  bool allEventsWellFormed{true};
  double prevTs{-1.0};
  std::set<std::uint32_t> distinctTids;
};

void InspectSingleTraceEvent(const nlohmann::json& ev, const std::string& expectedEscapedName,
                             TraceSchemaSummary& summary) {
  if (!ev.is_object() || !ev.contains("ph") || !ev.contains("pid") || !ev.contains("tid") || !ev.contains("name")) {
    summary.allEventsWellFormed = false;
    return;
  }
  const std::string ph = ev["ph"].get<std::string>();
  const std::string name = ev["name"].get<std::string>();
  if (ev["pid"].get<std::int64_t>() <= 0 || ev["tid"].get<std::uint32_t>() == 0) {
    summary.allEventsWellFormed = false;
  }

  if (ph == "M") {
    if (name == "thread_name" && ev.contains("args") && ev["args"].is_object() &&
        ev["args"].value("name", "") == "MainThread") {
      summary.sawMainMeta = true;
    }
    return;
  }

  if (!ev.contains("ts") || !ev["ts"].is_number() || !ev.contains("cat") || !ev["cat"].is_string() ||
      !ev.contains("args") || !ev["args"].is_object()) {
    summary.allEventsWellFormed = false;
    return;
  }

  const double ts = ev["ts"].get<double>();
  if (ts < 0.0) {
    summary.allEventsWellFormed = false;
  }
  if (summary.prevTs > ts) {
    summary.timestampsMonotonic = false;
  }
  summary.prevTs = ts;
  summary.distinctTids.insert(ev["tid"].get<std::uint32_t>());

  if (ph == "X") {
    if (!ev.contains("dur") || !ev["dur"].is_number() || ev["dur"].get<double>() < 0.0) {
      summary.allEventsWellFormed = false;
    }
    summary.sawMainFrame |= (name == "MainFrame");
    summary.sawSubScope |= (name == "SubScope");
    summary.sawAccumSpan |= (name == "MainAccumSession");
    summary.sawEscapedEvent |= (name == expectedEscapedName);
    summary.sawExitedWorker |= (name == "ExitedWorkerWork");
  } else if (ph == "C") {
    if (!ev["args"].contains("value") || !ev["args"]["value"].is_number_integer()) {
      summary.allEventsWellFormed = false;
    } else if (name == "Entities: User" && ev["args"]["value"].get<std::int64_t>() == 1234) {
      summary.sawCounter = true;
    }
  }
}

void ValidateChromeTraceSchema(const nlohmann::json& doc, const std::string& expectedEscapedName) {
  Check(doc.is_object(), "trace JSON root is an object");
  Check(doc.contains("traceEvents") && doc["traceEvents"].is_array(), "trace JSON contains traceEvents array");
  Check(doc.contains("displayTimeUnit") && doc["displayTimeUnit"] == "ms", "displayTimeUnit is ms");

  TraceSchemaSummary summary;
  for (const auto& ev : doc["traceEvents"]) {
    InspectSingleTraceEvent(ev, expectedEscapedName, summary);
  }

  Check(summary.allEventsWellFormed, "every trace event satisfies Chrome Trace / Perfetto JSON schema");
  Check(summary.timestampsMonotonic, "trace events are sorted monotonically by ts");
  Check(summary.sawMainMeta, "metadata thread_name event emitted for MainThread");
  Check(summary.sawMainFrame, "ScopedTimer recorded MainFrame ph:X event");
  Check(summary.sawSubScope, "nested ScopedTimer recorded SubScope ph:X event");
  Check(summary.sawAccumSpan, "AggregateProfilingSession recorded MainAccumSession ph:X event");
  Check(summary.sawEscapedEvent, "special characters in event name escaped and round-tripped cleanly");
  Check(summary.sawExitedWorker, "exited worker thread flushed its ring buffer before DumpJson");
  Check(summary.sawCounter, "PerfCounters::Report recorded Entities: User ph:C event with args.value=1234");
  Check(summary.distinctTids.size() >= 3U, "trace captured events from >= 3 distinct threads");
}

void TestTraceRecorderAndPerfUtilsWiring() {
  std::cout << "[TraceAndTiming: TraceRecorder JSON schema, PerfUtils routing, multi-thread & wraparound]\n";

  Logger::Init();
  octarine::TraceRecorder::Reset();
  PerfUtils::PerfCounters::Clear();
  Check(!octarine::TraceRecorder::IsActive(), "TraceRecorder inactive after Reset");

  // Inactive mode: PerfUtils still routes to Logger::Info.
  Logger::ClearHistory();
  { PROFILE_NAMED_SCOPE("InactiveLogTimer"); }
  PROFILE_COUNTER_SET("InactiveCounter", 77);
  PROFILE_COUNTERS_REPORT();
  {
    const auto hist = Logger::GetHistory();
    Check(HistoryContainsPrefix(hist, "TIMER: InactiveLogTimer:"),
          "ScopedTimer logs TIMER line when TraceRecorder is inactive");
    Check(HistoryContainsPrefix(hist, "COUNTER: InactiveCounter: 77"),
          "PerfCounters::Report logs COUNTER line when TraceRecorder is inactive");
  }

  // Active trace session: PerfUtils routes binary events to TraceRecorder with ZERO spdlog spam.
  const auto tempDir = std::filesystem::temp_directory_path() / "octarine_trace_and_timing_test";
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  const auto midDumpPath = (tempDir / "mid_concurrent.json").string();
  const auto finalDumpPath = (tempDir / "final_trace.json").string();
  const auto wrapDumpPath = (tempDir / "wrap_trace.json").string();

  OCT_TRACE_BEGIN_SESSION(4096);
  OCT_TRACE_SET_THREAD_NAME("MainThread");
  Check(octarine::TraceRecorder::IsActive(), "TraceRecorder active after BeginSession");

  Logger::ClearHistory();

  {
    PROFILE_NAMED_SCOPE("MainFrame");
    BusyWaitUs(100);
    {
      PROFILE_NAMED_SCOPE("SubScope");
      BusyWaitUs(50);
    }
    {
      AGGREGATE_PROFILE_SESSION("MainAccumSession");
      ACCUMULATE_PROFILE_SCOPE("InnerAccumPart");
      BusyWaitUs(40);
    }
  }

  // Verify Registry::UpdatePhaseTimed also works cleanly with OCTARINE_PROFILING + active TraceRecorder.
  {
    Registry timedReg;
    timedReg.SetSystemTimingEnabled(true);
    auto s = timedReg.RegisterBulkSystem([](const ContextFacade&) { BusyWaitUs(50); });
    timedReg.Update(1.0f / 60.0f);
    Check(timedReg.GetLastSystemTimingsNs()[s.Id()] >= 30'000ULL,
          "Registry::UpdatePhaseTimed works cleanly under OCTARINE_PROFILING + TraceRecorder");
  }

  PROFILE_COUNTER_SET("Entities: User", 1234);
  PROFILE_COUNTERS_REPORT();

  const std::string specialName = "Quote\"Slash\\Line\nTab\tCtrl\x01";
  octarine::TraceRecorder::RecordComplete(specialName.c_str(), "cat\"\\x", octarine::TraceRecorder::NowNs(), 2500ULL);

  // Spawn 2 workers that record and EXIT before DumpJson (tests thread-exit flush).
  {
    std::vector<std::thread> shortLived;
    shortLived.reserve(2);
    for (int i = 0; i < 2; ++i) {
      shortLived.emplace_back([i] {
        const std::string tName = "ShortWorker_" + std::to_string(i);
        octarine::TraceRecorder::SetThreadName(tName.c_str());
        for (int k = 0; k < 10; ++k) {
          PROFILE_NAMED_SCOPE("ExitedWorkerWork");
          BusyWaitUs(10);
        }
      });
    }
    for (auto& t : shortLived) {
      t.join();
    }
  }

  // Spawn 2 live workers actively recording DURING a concurrent DumpJson call.
  std::atomic<bool> stopLive{false};
  std::atomic<int> liveReady{0};
  std::vector<std::thread> liveWorkers;
  liveWorkers.reserve(2);
  for (int i = 0; i < 2; ++i) {
    liveWorkers.emplace_back([i, &stopLive, &liveReady] {
      const std::string tName = "LiveWorker_" + std::to_string(i);
      octarine::TraceRecorder::SetThreadName(tName.c_str());
      liveReady.fetch_add(1, std::memory_order_release);
      while (!stopLive.load(std::memory_order_acquire)) {
        PROFILE_NAMED_SCOPE("LiveWorkerWork");
        std::this_thread::yield();
      }
    });
  }
  while (liveReady.load(std::memory_order_acquire) < 2) {
    std::this_thread::yield();
  }
  BusyWaitUs(200);

  const bool midOk = OCT_TRACE_DUMP_JSON(midDumpPath);
  Check(midOk, "concurrent DumpJson while live workers record succeeds");

  stopLive.store(true, std::memory_order_release);
  for (auto& t : liveWorkers) {
    t.join();
  }

  // Verify zero spdlog TIMER/COUNTER/ACCUM emission during active trace capture.
  {
    const auto hist = Logger::GetHistory();
    Check(!HistoryContainsPrefix(hist, "TIMER:"), "zero TIMER spdlog strings emitted while TraceRecorder is active");
    Check(!HistoryContainsPrefix(hist, "COUNTER:"),
          "zero COUNTER spdlog strings emitted while TraceRecorder is active");
    Check(!HistoryContainsPrefix(hist, "ACCUM:"), "zero ACCUM spdlog strings emitted while TraceRecorder is active");
  }

  OCT_TRACE_END_SESSION();
  Check(!octarine::TraceRecorder::IsActive(), "TraceRecorder inactive after EndSession");
  Check(octarine::TraceRecorder::BufferedEventCount() > 0U, "events retained after EndSession for DumpJson");

  const bool finalOk = OCT_TRACE_DUMP_JSON(finalDumpPath);
  Check(finalOk, "final DumpJson after EndSession succeeds");

  // Parse both mid-run and final JSON files with nlohmann::json.
  {
    std::ifstream midIn(midDumpPath);
    Check(midIn.is_open(), "mid-run trace file readable");
    const auto midDoc = nlohmann::json::parse(midIn);
    Check(midDoc.contains("traceEvents") && midDoc["traceEvents"].is_array() && !midDoc["traceEvents"].empty(),
          "mid-run concurrent trace JSON parses cleanly with events");
  }
  {
    std::ifstream finalIn(finalDumpPath);
    Check(finalIn.is_open(), "final trace file readable");
    const auto finalDoc = nlohmann::json::parse(finalIn);
    ValidateChromeTraceSchema(finalDoc, specialName);
  }

  // Ring-buffer wraparound test (capacity 16, record 40 events -> newest 16 survive in order).
  octarine::TraceRecorder::Reset();
  octarine::TraceRecorder::BeginSession(16);
  const std::uint64_t baseTs = octarine::TraceRecorder::NowNs();
  for (int i = 0; i < 40; ++i) {
    const std::string evName = "wrap_" + std::to_string(i);
    octarine::TraceRecorder::RecordComplete(evName.c_str(), "wrap", baseTs + static_cast<std::uint64_t>(i) * 1000ULL,
                                            500ULL);
  }
  octarine::TraceRecorder::EndSession();
  CheckEq(octarine::TraceRecorder::BufferedEventCount(), std::size_t{16},
          "ring buffer caps retained events at fixed capacity (16)");
  Check(octarine::TraceRecorder::DumpJson(wrapDumpPath), "wraparound trace DumpJson succeeds");
  {
    std::ifstream wrapIn(wrapDumpPath);
    const auto wrapDoc = nlohmann::json::parse(wrapIn);
    const auto& events = wrapDoc["traceEvents"];
    CheckEq(events.size(), std::size_t{16}, "wraparound JSON contains exact 16 surviving events");
    bool exactOrder = (events.size() == 16);
    for (std::size_t i = 0; i < events.size(); ++i) {
      if (events[i]["name"].get<std::string>() != ("wrap_" + std::to_string(24 + static_cast<int>(i)))) {
        exactOrder = false;
      }
    }
    Check(exactOrder, "wraparound ring retains newest 16 events (wrap_24..wrap_39) in exact order");
  }

  octarine::TraceRecorder::Reset();
  PerfUtils::PerfCounters::Clear();
  std::filesystem::remove_all(tempDir, ec);
}

#else

void TestNonProfilingStubs() {
  std::cout << "[TraceAndTiming: non-profiling build zero-overhead stubs]\n";
  static_assert(!octarine::TraceRecorder::IsActive(), "TraceRecorder::IsActive() must be constexpr false when off");

  int sideEffect = 0;
  OCT_TRACE_BEGIN_SESSION(++sideEffect);
  OCT_TRACE_SET_THREAD_NAME((++sideEffect, "Main"));
  OCT_TRACE_COUNTER("Counter", ++sideEffect);
  const bool dumped = OCT_TRACE_DUMP_JSON((++sideEffect, "unused.json"));
  OCT_TRACE_END_SESSION();
  PROFILE_NAMED_SCOPE((++sideEffect, "DisabledScope"));
  ACCUMULATE_PROFILE_SCOPE((++sideEffect, "DisabledAccum"));
  AGGREGATE_PROFILE_SESSION((++sideEffect, "DisabledSession"));
  PROFILE_COUNTER_ADD("DisabledCounter", ++sideEffect);
  PROFILE_COUNTERS_REPORT();

  Check(!dumped, "disabled OCT_TRACE_DUMP_JSON evaluates to false");
  CheckEq(sideEffect, 0, "disabled tracing and profiling macros do not evaluate arguments");
  CheckEq(octarine::TraceRecorder::BufferedEventCount(), std::size_t{0}, "disabled TraceRecorder buffers 0 events");
}

#endif

}  // namespace

int main() {
  try {
    TestMultiSubstepRegistryTiming();
    TestThreadLocalProfilingAccumulator();
#ifdef OCTARINE_PROFILING
    TestTraceRecorderAndPerfUtilsWiring();
#else
    TestNonProfilingStubs();
#endif
    return octarine::test::ReportSummary("TraceAndTimingTest");
  } catch (const std::exception& e) {
    std::cerr << "[TraceAndTimingTest EXCEPTION] " << e.what() << "\n";
    return 1;
  } catch (...) {
    std::cerr << "[TraceAndTimingTest EXCEPTION] unknown exception\n";
    return 1;
  }
}
