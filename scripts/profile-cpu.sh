#!/usr/bin/env bash
# Cross-platform CPU profiler driver for Octarine Engine (macOS sample/xctrace + Linux perf).
#
# Builds the requested CMake preset (default: player-perf) unless --no-build is set, verifies
# symbol/debug-map readiness, captures a CPU profile + optional memory snapshot, and prints
# a concise top-functions summary while saving raw profiler artifacts to --out-dir.
#
# Usage:
#   scripts/profile-cpu.sh [options] -- <cmd...>
#
# Options:
#   --preset NAME      CMake preset to build/inspect (default: player-perf)
#   --target NAME      CMake build target (default: inferred from <cmd[0]>, else OctarineEngine)
#   --duration SEC     Sampling duration in seconds (default: 5)
#   --warmup SEC       Seconds to wait after launch before attaching sample/perf (default: 1 on macOS, 0 on Linux)
#   --out-dir DIR      Output directory for raw artifacts (default: build/profile-results/<timestamp>)
#   --mode MODE        Profiler backend: auto | sample | xctrace | perf (default: auto)
#   --no-build         Skip CMake configure/build step
#   --no-memory        Skip optional macOS footprint/vmmap snapshot
#   --top N            Number of top functions to print in summary (default: 30)
#   -h, --help         Show this help message
#
# Examples:
#   scripts/profile-cpu.sh --preset player-perf --duration 5 -- \
#     ./build/player-perf/bin/release/OctarineBenchmarks --benchmark_filter=ECS/Iterate/Serial
#   scripts/profile-cpu.sh --no-build --mode xctrace --duration 10 -- \
#     ./build/player-perf/bin/release/OctarineEngine /path/to/game --headless --startup-mode benchmark_bot

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "$script_dir/.." && pwd)"

usage() {
  sed -n '2,28p' "$0" | sed 's/^# \{0,1\}//'
}

preset="player-perf"
target=""
duration=5
warmup=""
out_dir=""
mode="auto"
do_build=1
do_memory=1
top_n=30
cmd=()

while [[ $# -gt 0 ]]; do
  case "$1" in
    --preset)
      [[ $# -ge 2 ]] || { echo "error: --preset requires a value" >&2; exit 2; }
      preset="$2"; shift 2 ;;
    --preset=*)
      preset="${1#--preset=}"; shift ;;
    --target)
      [[ $# -ge 2 ]] || { echo "error: --target requires a value" >&2; exit 2; }
      target="$2"; shift 2 ;;
    --target=*)
      target="${1#--target=}"; shift ;;
    --duration)
      [[ $# -ge 2 ]] || { echo "error: --duration requires a value" >&2; exit 2; }
      duration="$2"; shift 2 ;;
    --duration=*)
      duration="${1#--duration=}"; shift ;;
    --warmup)
      [[ $# -ge 2 ]] || { echo "error: --warmup requires a value" >&2; exit 2; }
      warmup="$2"; shift 2 ;;
    --warmup=*)
      warmup="${1#--warmup=}"; shift ;;
    --out-dir)
      [[ $# -ge 2 ]] || { echo "error: --out-dir requires a value" >&2; exit 2; }
      out_dir="$2"; shift 2 ;;
    --out-dir=*)
      out_dir="${1#--out-dir=}"; shift ;;
    --mode)
      [[ $# -ge 2 ]] || { echo "error: --mode requires a value" >&2; exit 2; }
      mode="$2"; shift 2 ;;
    --mode=*)
      mode="${1#--mode=}"; shift ;;
    --no-build)
      do_build=0; shift ;;
    --no-memory)
      do_memory=0; shift ;;
    --top)
      [[ $# -ge 2 ]] || { echo "error: --top requires a value" >&2; exit 2; }
      top_n="$2"; shift 2 ;;
    --top=*)
      top_n="${1#--top=}"; shift ;;
    -h|--help)
      usage; exit 0 ;;
    --)
      shift
      cmd=("$@")
      break ;;
    -*)
      echo "error: unknown option '$1' (pass --help for usage)" >&2
      exit 2 ;;
    *)
      cmd=("$@")
      break ;;
  esac
done

if [[ ${#cmd[@]} -eq 0 ]]; then
  echo "error: missing command after '--' (pass --help for usage)" >&2
  exit 2
fi

if ! [[ "$duration" =~ ^[0-9]+([.][0-9]+)?$ ]]; then
  echo "error: --duration must be a non-negative number (got '$duration')" >&2
  exit 2
fi
if ! [[ "$top_n" =~ ^[1-9][0-9]*$ ]]; then
  echo "error: --top must be a positive integer (got '$top_n')" >&2
  exit 2
fi

uname_s="$(uname -s)"
case "$mode" in
  auto)
    if [[ "$uname_s" == "Darwin" ]]; then
      mode="sample"
    elif [[ "$uname_s" == "Linux" ]]; then
      mode="perf"
    else
      echo "error: unsupported platform '$uname_s' (supported: Darwin, Linux)" >&2
      exit 2
    fi
    ;;
  sample|xctrace)
    if [[ "$uname_s" != "Darwin" ]]; then
      echo "error: --mode $mode is only supported on macOS (host is $uname_s)" >&2
      exit 2
    fi
    ;;
  perf)
    if [[ "$uname_s" != "Linux" ]]; then
      echo "error: --mode perf is only supported on Linux (host is $uname_s)" >&2
      exit 2
    fi
    ;;
  *)
    echo "error: invalid --mode '$mode' (expected auto, sample, xctrace, or perf)" >&2
    exit 2 ;;
esac

if [[ -z "$warmup" ]]; then
  if [[ "$uname_s" == "Darwin" ]]; then
    warmup=1
  else
    warmup=0
  fi
fi
if ! [[ "$warmup" =~ ^[0-9]+(\.[0-9]+)?$ ]]; then
  echo "error: --warmup must be a non-negative number (got '$warmup')" >&2
  exit 2
fi

if [[ -z "$out_dir" ]]; then
  stamp="$(date +%Y%m%d_%H%M%S)"
  out_dir="$repo_root/build/profile-results/${stamp}_${mode}"
fi
mkdir -p "$out_dir"

cmd_bin="${cmd[0]}"
cmd_base="$(basename "$cmd_bin")"
if [[ -z "$target" ]]; then
  if [[ "$cmd_base" == "OctarineBenchmarks" ]]; then
    target="OctarineBenchmarks"
  else
    target="OctarineEngine"
  fi
fi

build_dir="$repo_root/build/$preset"
if [[ $do_build -eq 1 ]]; then
  echo "[profile-cpu] Building preset '$preset' target '$target'..." >&2
  extra_cmake_args=()
  if [[ "$target" == "OctarineBenchmarks" ]]; then
    extra_cmake_args+=(-DOCTARINE_ENABLE_BENCHMARKS=ON)
  fi
  if [[ ! -f "$build_dir/CMakeCache.txt" ]] || \
     [[ "$target" == "OctarineBenchmarks" && ! $(grep -q "OCTARINE_ENABLE_BENCHMARKS:BOOL=ON" "$build_dir/CMakeCache.txt" && echo ok) ]]; then
    cmake --preset "$preset" ${extra_cmake_args[@]+"${extra_cmake_args[@]}"} >&2
  fi
  cmake --build "$build_dir" --target "$target" >&2
fi

resolve_inspect_binary() {
  if [[ -x "$cmd_bin" ]] && file "$cmd_bin" 2>/dev/null | grep -qiE 'Mach-O|ELF'; then
    echo "$cmd_bin"
    return 0
  fi
  if [[ -d "$build_dir/bin" ]]; then
    local found
    found="$(find "$build_dir/bin" -type f -name "$target" -perm -u+x 2>/dev/null | head -n 1 || true)"
    if [[ -n "$found" ]]; then
      echo "$found"
      return 0
    fi
  fi
  return 1
}

check_macos_debug_map() {
  local bin_path="$1"
  local report_file="$out_dir/debug_map_check.txt"
  echo "[profile-cpu] Inspecting macOS debug map: $bin_path" >&2
  {
    echo "binary: $bin_path"
    if command -v dwarfdump >/dev/null 2>&1; then
      echo "--- dwarfdump --uuid ---"
      dwarfdump --uuid "$bin_path" 2>&1 || true
    fi
    if command -v dsymutil >/dev/null 2>&1; then
      echo "--- dsymutil --dump-debug-map (head) ---"
      dsymutil --dump-debug-map "$bin_path" 2>&1 | head -n 40 || true
    fi
  } >"$report_file"

  if command -v dsymutil >/dev/null 2>&1; then
    local oso_count
    oso_count="$(dsymutil --dump-debug-map "$bin_path" 2>/dev/null | grep -c 'filename:' || true)"
    if [[ "$oso_count" -eq 0 ]]; then
      echo "[profile-cpu] WARNING: no N_OSO debug-map entries found in $bin_path (ThinLTO -Wl,-object_path_lto or -g may be missing; line-level symbolication may be degraded)." >&2
    else
      echo "[profile-cpu] Debug map OK: $oso_count object entry/entries recorded (saved to $report_file)." >&2
    fi
  fi
}

check_linux_symbols() {
  local bin_path="$1"
  local report_file="$out_dir/symbol_check.txt"
  echo "[profile-cpu] Inspecting Linux ELF symbols: $bin_path" >&2
  {
    echo "binary: $bin_path"
    file "$bin_path" 2>&1 || true
    if command -v readelf >/dev/null 2>&1; then
      readelf -S "$bin_path" 2>&1 | grep -E 'debug_line|symtab' || true
    elif command -v dwarfdump >/dev/null 2>&1; then
      dwarfdump --uuid "$bin_path" 2>&1 || true
    fi
  } >"$report_file"

  if file "$bin_path" 2>/dev/null | grep -q 'stripped' && ! file "$bin_path" 2>/dev/null | grep -q 'not stripped'; then
    echo "[profile-cpu] WARNING: $bin_path appears stripped; perf call stacks may show raw addresses." >&2
  fi
}

extract_macos_sample_top() {
  local sample_file="$1"
  local summary_file="$2"
  local limit="$3"
  awk -v limit="$limit" '
    /^Sort by top of stack, same collapsed/ { in_top = 1; print; next }
    in_top && /^$/ { exit }
    in_top {
      print
      count++
      if (count >= limit) exit
    }
  ' "$sample_file" >"$summary_file"

  if [[ ! -s "$summary_file" ]]; then
    head -n "$limit" "$sample_file" >"$summary_file"
  fi
}

run_macos_sample() {
  if ! command -v /usr/bin/sample >/dev/null 2>&1; then
    echo "error: /usr/bin/sample not found" >&2
    exit 1
  fi

  local sample_out="$out_dir/sample.txt"
  local sample_err="$out_dir/sample.stderr.log"
  local top_out="$out_dir/top_functions.txt"
  local cmd_log="$out_dir/command.log"
  local child_pid=""

  cleanup_child() {
    if [[ -n "$child_pid" ]] && kill -0 "$child_pid" 2>/dev/null; then
      kill -TERM "$child_pid" 2>/dev/null || true
      wait "$child_pid" 2>/dev/null || true
    fi
  }
  trap cleanup_child EXIT
  trap 'cleanup_child; exit 130' INT
  trap 'cleanup_child; exit 143' TERM

  echo "[profile-cpu] Launching command: ${cmd[*]}" >&2
  "${cmd[@]}" >"$cmd_log" 2>&1 &
  child_pid=$!

  if [[ "$warmup" != "0" ]]; then
    sleep "$warmup"
  fi

  if ! kill -0 "$child_pid" 2>/dev/null; then
    wait "$child_pid" || true
    child_pid=""
    echo "[profile-cpu] WARNING: target process exited during warmup (${warmup}s). Re-run with --warmup 0 or a longer workload." >&2
    echo "[profile-cpu] Command log: $cmd_log" >&2
    exit 1
  fi

  echo "[profile-cpu] Running /usr/bin/sample $child_pid $duration 1 -mayDie -file $sample_out" >&2
  /usr/bin/sample "$child_pid" "$duration" 1 -mayDie -file "$sample_out" >/dev/null 2>"$sample_err" || true

  if [[ $do_memory -eq 1 ]] && kill -0 "$child_pid" 2>/dev/null; then
    if command -v footprint >/dev/null 2>&1; then
      echo "[profile-cpu] Capturing footprint snapshot..." >&2
      footprint -p "$child_pid" >"$out_dir/footprint.txt" 2>&1 || true
    fi
    if command -v vmmap >/dev/null 2>&1; then
      echo "[profile-cpu] Capturing vmmap summary..." >&2
      vmmap --summary "$child_pid" >"$out_dir/vmmap_summary.txt" 2>&1 || true
    fi
  fi

  cleanup_child
  trap - EXIT INT TERM

  if [[ ! -f "$sample_out" ]]; then
    echo "error: sample did not write $sample_out" >&2
    if [[ -s "$sample_err" ]]; then
      echo "--- sample stderr ($sample_err) ---" >&2
      cat "$sample_err" >&2
    fi
    exit 1
  fi

  extract_macos_sample_top "$sample_out" "$top_out" "$top_n"
  echo "=== Top Functions (macOS sample, top $top_n) ==="
  cat "$top_out"
  echo ""
  echo "Artifacts saved under: $out_dir"
  echo "  sample:        $sample_out"
  echo "  top_functions: $top_out"
  [[ -f "$out_dir/footprint.txt" ]] && echo "  footprint:     $out_dir/footprint.txt"
  [[ -f "$out_dir/vmmap_summary.txt" ]] && echo "  vmmap:         $out_dir/vmmap_summary.txt"
  echo "  command_log:   $cmd_log"
}

run_macos_xctrace() {
  local dev_dir=""
  dev_dir="$(xcode-select -p 2>/dev/null || true)"
  if [[ "$dev_dir" == *"CommandLineTools"* ]] || ! xcrun --find xctrace >/dev/null 2>&1; then
    echo "error: --mode xctrace requires full Xcode.app (active developer dir: '${dev_dir:-none}'). Use --mode sample with CommandLineTools." >&2
    exit 1
  fi

  local trace_out="$out_dir/profile.trace"
  local export_out="$out_dir/xctrace_export.xml"
  echo "[profile-cpu] Running xcrun xctrace record (Time Profiler, ${duration}s)..." >&2
  xcrun xctrace record \
    --template "Time Profiler" \
    --time-limit "${duration}s" \
    --output "$trace_out" \
    --launch -- "${cmd[@]}" >&2

  if xcrun xctrace export --input "$trace_out" --toc >"$out_dir/xctrace_toc.xml" 2>/dev/null; then
    xcrun xctrace export --input "$trace_out" \
      --xpath '/trace-toc/run[@number="1"]/data/table[@schema="time-profile"]' \
      >"$export_out" 2>/dev/null || true
  fi

  echo "=== macOS xctrace Capture Complete ==="
  echo "Artifacts saved under: $out_dir"
  echo "  trace: $trace_out"
  [[ -f "$export_out" ]] && echo "  xml:   $export_out"
}

run_linux_perf() {
  if ! command -v perf >/dev/null 2>&1; then
    echo "error: 'perf' not found in PATH (install linux-tools / perf)" >&2
    exit 1
  fi

  if [[ -r /proc/sys/kernel/perf_event_paranoid ]]; then
    local paranoid
    paranoid="$(cat /proc/sys/kernel/perf_event_paranoid)"
    if [[ "$paranoid" -gt 1 ]]; then
      echo "[profile-cpu] WARNING: kernel.perf_event_paranoid=$paranoid (>1); hardware PMU events may be restricted (try: sudo sysctl kernel.perf_event_paranoid=1)." >&2
    fi
  fi

  local stat_out="$out_dir/perf_stat.txt"
  local perf_data="$out_dir/perf.data"
  local report_out="$out_dir/perf_report.txt"
  local stat_log="$out_dir/command_stat.log"
  local rec_log="$out_dir/command_record.log"
  local events="task-clock,cycles,instructions,branches,branch-misses,L1-dcache-loads,L1-dcache-load-misses,LLC-loads,LLC-load-misses"

  local run_prefix=()
  if [[ "$duration" != "0" ]] && command -v timeout >/dev/null 2>&1; then
    run_prefix=(timeout --signal=INT "${duration}s")
  fi

  local perf_delay_args=()
  if [[ "$warmup" != "0" && "$warmup" != "0.0" ]]; then
    local warmup_ms
    warmup_ms="$(awk -v w="$warmup" 'BEGIN { printf "%d", int(w * 1000 + 0.5) }')"
    if [[ "$warmup_ms" -gt 0 ]]; then
      perf_delay_args=(-D "$warmup_ms")
    fi
  fi

  echo "[profile-cpu] Running perf stat..." >&2
  set +e
  perf stat ${perf_delay_args[@]+"${perf_delay_args[@]}"} -e "$events" -o "$stat_out" -- \
    ${run_prefix[@]+"${run_prefix[@]}"} "${cmd[@]}" >"$stat_log" 2>&1
  local stat_rc=$?
  set -e
  if [[ $stat_rc -ne 0 && $stat_rc -ne 124 && $stat_rc -ne 130 ]]; then
    echo "[profile-cpu] WARNING: perf stat target exited with code $stat_rc (see $stat_log)" >&2
  fi

  echo "[profile-cpu] Running perf record -F 999 -g --call-graph fp..." >&2
  set +e
  perf record ${perf_delay_args[@]+"${perf_delay_args[@]}"} -F 999 -g --call-graph fp -o "$perf_data" -- \
    ${run_prefix[@]+"${run_prefix[@]}"} "${cmd[@]}" >"$rec_log" 2>&1
  local rec_rc=$?
  set -e
  if [[ $rec_rc -ne 0 && $rec_rc -ne 124 && $rec_rc -ne 130 ]]; then
    echo "[profile-cpu] WARNING: perf record target exited with code $rec_rc (see $rec_log)" >&2
  fi

  if [[ -f "$perf_data" ]]; then
    perf report --stdio --no-children --percent-limit 1 -i "$perf_data" >"$report_out" 2>&1 || true
  fi

  echo "=== Linux perf stat ==="
  [[ -f "$stat_out" ]] && cat "$stat_out"
  echo ""
  echo "=== Top Functions (perf report --no-children --percent-limit 1, top $top_n lines) ==="
  if [[ -f "$report_out" ]]; then
    head -n "$top_n" "$report_out"
  fi
  echo ""
  echo "Artifacts saved under: $out_dir"
  echo "  perf_stat:   $stat_out"
  echo "  perf_data:   $perf_data"
  echo "  perf_report: $report_out"
}

inspect_bin="$(resolve_inspect_binary || true)"
if [[ -n "$inspect_bin" ]]; then
  if [[ "$uname_s" == "Darwin" ]]; then
    check_macos_debug_map "$inspect_bin"
  elif [[ "$uname_s" == "Linux" ]]; then
    check_linux_symbols "$inspect_bin"
  fi
fi

case "$mode" in
  sample) run_macos_sample ;;
  xctrace) run_macos_xctrace ;;
  perf) run_linux_perf ;;
esac
