# Profiling and benchmarks

Octarine Engine provides four layers of performance tooling: zero-overhead external CPU profiling
(`player-perf` + `scripts/profile-cpu.sh`), compile-time instrumentation (`player-profile` with
`PerfUtils`, Perfetto `--trace-out`, Lua profiling, and GPU counters), isolated per-frame heap
allocation tracking (`OCTARINE_ENABLE_ALLOC_TRACKING=ON`), and headless C++ Google Benchmarks
(`scripts/bench-micro.sh`).

## 1. Build Presets & Profiling Modes

| Preset / Build Flag | Compiler & Instrumentation | Best For |
|---|---|---|
| **`player-perf`** | `-O3`, `-gline-tables-only`, ThinLTO debug maps, frame pointers, no ImGui, `OCTARINE_ENABLE_PROFILING=OFF` | Unbiased CPU call stacks (`scripts/profile-cpu.sh`: macOS `/usr/bin/sample` + `dsymutil` + `footprint`/`vmmap`, Linux `perf stat`/`perf record`). |
| **`player-profile`** | `RelWithDebInfo`, `OCTARINE_ENABLE_PROFILING=ON` (`OCTARINE_PROFILING`) | `PerfUtils` `TIMER:`/`ACCUM:`/`COUNTER:` logs, `--trace-out` Perfetto timelines, `OCTARINE_LUA_PROFILE=1`, and GPU sync/pass counters. |
| **`player-debug`** | Debug + Dear ImGui (`--dev`) | Live in-game `DebugSystemProfilerPanel` (`SystemProfilerTracker`), ECS/UI inspection. |
| **`-DOCTARINE_ENABLE_ALLOC_TRACKING=ON`** *(isolated non-release build)* | Opt-in `FrameAllocTracker` (forced `OFF` in `release`/`ship`/sanitizer builds) | Steady-state per-frame C++/Lua heap allocation auditing (`OCTARINE_ALLOC_TRACE=1`). |

```bash
# Unbiased CPU profiling (default macOS backend: /usr/bin/sample; --mode xctrace requires full Xcode.app)
scripts/profile-cpu.sh --preset player-perf --duration 5 -- \
  ./build/player-perf/bin/release/OctarineBenchmarks --benchmark_filter=ECS/Iterate/Serial

# Profiling build with Perfetto timeline export (load in ui.perfetto.dev)
cmake --preset player-profile && cmake --build build/player-profile
./build/player-profile/bin/relwithdebinfo/OctarineEngine /path/to/game \
  --headless --trace-out build/profile-results/trace.json
```

## 2. Live ECS System Timings vs. In-Code `PerfUtils` Timers

- **Live ImGui Profiler (`SystemProfilerTracker` -> `DebugSystemProfilerPanel`):** Reads
  `Registry::GetLastSystemTimingsNs()` and `Registry::GetLastFlushTimingNs()`, recorded directly by
  `Registry::Update` in ImGui builds (independent of `PerfUtils` macros; `SystemProfilerTracker`
  only uses `PerfUtils::GetPercentile` as a math helper).
- **In-Code `PerfUtils` Macros (`src/General/PerfUtils.h`, `OCTARINE_ENABLE_PROFILING=ON`):**
  Compiled out to `((void)0)` unless `OCTARINE_PROFILING` is defined. Emits `TIMER:`/`ACCUM:`/
  `COUNTER:` log lines and populates `--trace-out` Perfetto Chrome-trace JSON:

| Macro | Use |
|---|---|
| `PROFILE_SCOPE` | Time the enclosing scope, labeled by function name. Emits a `TIMER:` line. |
| `PROFILE_NAMED_SCOPE(name)` | Same, with an explicit label. |
| `ACCUMULATE_PROFILE_SCOPE(name)` | Accumulate time across many calls under one label (per-frame totals). |
| `PROFILE_COUNTER_ADD/SET/INC(name, ...)` | Numeric counters (e.g. `Render: SdlDrawGeometry`, `Minimap: Uploads`). |
| `PROFILE_COUNTERS_REPORT()` | Dump accumulated counters. |

## 3. Lua, Allocation, and GPU Profiling Knobs (Non-Shipped Only)

- **Lua & `sol2` Profiler (`player-profile`):**
  - `OCTARINE_LUA_PROFILE=1` and `OCTARINE_LUA_PROFILE_OUT=<path>` emit per-script timings, custom
    `perf_scope_begin`/`perf_scope_end` sub-scopes, top-25 `sol2` binding call counts (add
    `OCTARINE_LUA_PROFILE_SOL_TIMING=1` for per-call timing), and GC sweep stats.
  - `OCTARINE_LUA_GC_MODE=gen|inc` switches Lua 5.5 garbage collector mode for A/B comparison.
- **Steady-State Heap Allocation Tracking (`-DOCTARINE_ENABLE_ALLOC_TRACKING=ON`):**
  - `OCTARINE_ALLOC_TRACE=1 OCTARINE_ALLOC_TRACE_WARMUP=10 OCTARINE_ALLOC_TRACE_OUT=<path>` records
    per-frame C++/Lua allocations while filtering scene-load warmup frames.
- **Headless Hardware GPU & Shader Ablations:**
  - `--gpu-offscreen --gpu-size <WxH>` (e.g. `1280x800` or `2256x1504`) exercises the real SDL 3.4
    GPU renderer without a desktop window or VSync cap. Always validate real swapchain/compositor
    frame pacing in a live window as well, since `--gpu-offscreen` bypasses `SDL_Window` and
    `SDL_RenderPresent`.
  - `OCTARINE_GPU_SYNC_TIMING=1` records post-Present `Render: GpuWaitIdle` (end-to-end GPU
    execution time); `OCTARINE_GPU_SYNC_PASSES=1` adds per-pass waits (`GpuWaitWorld`,
    `GpuWaitBloom`, `GpuWaitWorldPost` - note that SDL 3.4 defers GPU submission, so pass waits
    reflect recording flushes while `GpuWaitIdle` captures true end-to-end GPU time).
  - Shader pass ablations: `OCTARINE_DISABLE_BLOOM=1`, `OCTARINE_DISABLE_WORLD_POST=1`,
    `OCTARINE_DISABLE_ACCESS_POST=1`.

## 4. Micro-Benchmarks (`scripts/bench-micro.sh`) & Macro Runs (`scripts/bench.sh`)

Targeted headless C++ benchmarks (`ECS/`, `Sys/`, `Pipeline/`, `Frame/`, `Misc/`) live in
`tests/benchmarks/` and build into `OctarineBenchmarks` when `OCTARINE_ENABLE_BENCHMARKS=ON`:

```bash
# Quick microbenchmark run (default preset: player-release)
scripts/bench-micro.sh --tier Sys --quick

# Full 3-rep run with PMU hardware counters (--hw-counters), saved as a baseline
scripts/bench-micro.sh --full --label before

# Diff against a saved baseline via scripts/bench_compare.py
scripts/bench-micro.sh --full --label after --baseline build/bench-results/<timestamp>_before.json
```

For quick example-game macro runs, `scripts/bench.sh [duration_seconds]` (default `8s`, override
with `OCT_BENCH_GAME` and `OCT_BENCH_MODE`) builds `player-profile`, runs headless with dummy
drivers, and formats `TIMER:` output via `scripts/parse_bench_output.py`. Downstream games should
prefer dedicated modal-free gameplay benchmarks and serial interleaved A/B runners (e.g. Gravewarden's
`benchmark_gameplay` + `tools/perf_ab.py`).

## 5. CI and the Dashboard

`.github/workflows/benchmark.yml` runs on manual `workflow_dispatch` on a self-hosted runner for
stable numbers and publishes micro + macro trends via `benchmark-action/github-action-benchmark` to
GitHub Pages (`dev/bench/`). Regressions past the **200%** alert threshold are flagged as advisory
and do not fail PR gates.
