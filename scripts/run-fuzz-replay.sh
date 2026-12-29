#!/usr/bin/env bash
# Shared local & CI runner for Octarine Engine libFuzzer targets.
#
# Modes:
#   --mode replay (default): Replay checked-in seed corpora (-runs=0) across all
#     built targets in <build-dir>/bin/fuzz/ (auto-discovers targets, corpora, and
#     dictionaries, including newly added fuzz targets such as fuzz_particle_render).
#   --mode fuzz: Run a bounded fuzzing campaign on a single --target into a mutable
#     --work-dir without mutating checked-in seed corpora, minimizing crashers on failure.
#   --list-targets / --list-targets-json: Discover non-smoke fuzz targets declared
#     under tests/fuzz/ (for dynamic CI matrix generation).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

MODE="replay"
BUILD_DIR="${REPO_ROOT}/build/clang-fuzz"
TARGET_FILTER=""
MAX_TOTAL_TIME="600"
TIMEOUT_SEC="5"
RSS_LIMIT_MB="2048"
WORK_DIR=""
ARTIFACT_DIR=""
MERGE_WORK_DIR="0"

usage() {
  cat <<'EOF'
Usage: scripts/run-fuzz-replay.sh [options]

Options:
  --mode <replay|fuzz>       Execution mode (default: replay)
  --build-dir <path>         Fuzz build directory (default: build/clang-fuzz)
  --target <name>            Run only the specified fuzz target (required for --mode fuzz)
  --max-total-time <sec>     Max campaign seconds in fuzz mode (default: 600)
  --timeout <sec>            Per-input timeout seconds in fuzz mode (default: 5)
  --rss-limit-mb <mb>        RSS limit in MB in fuzz mode (default: 2048)
  --work-dir <path>          Mutable working corpus directory for fuzz mode
  --artifact-dir <path>      Crash/OOM/timeout artifact directory for fuzz mode
  --merge-work-dir           Compact --work-dir with -merge=1 after a clean fuzz run
  --list-targets             Print non-smoke fuzz targets declared under tests/fuzz/
  --list-targets-json        Print declared non-smoke fuzz targets as a JSON array
  -h, --help                 Show this help text
EOF
}

require_opt_arg() {
  if [ "$#" -lt 2 ] || [ -z "$2" ]; then
    echo "Error: option '$1' requires a non-empty argument." >&2
    usage >&2
    exit 2
  fi
}

strip_trailing_slashes() {
  local p="$1"
  while [ "${#p}" -gt 1 ] && [ "${p%/}" != "${p}" ]; do
    p="${p%/}"
  done
  printf '%s' "${p}"
}

while [ $# -gt 0 ]; do
  case "$1" in
    --mode)
      require_opt_arg "$@"
      MODE="$2"
      shift 2
      ;;
    --build-dir)
      require_opt_arg "$@"
      BUILD_DIR="$2"
      shift 2
      ;;
    --target)
      require_opt_arg "$@"
      TARGET_FILTER="$2"
      shift 2
      ;;
    --max-total-time)
      require_opt_arg "$@"
      MAX_TOTAL_TIME="$2"
      shift 2
      ;;
    --timeout)
      require_opt_arg "$@"
      TIMEOUT_SEC="$2"
      shift 2
      ;;
    --rss-limit-mb)
      require_opt_arg "$@"
      RSS_LIMIT_MB="$2"
      shift 2
      ;;
    --work-dir)
      require_opt_arg "$@"
      WORK_DIR="$2"
      shift 2
      ;;
    --artifact-dir)
      require_opt_arg "$@"
      ARTIFACT_DIR="$2"
      shift 2
      ;;
    --merge-work-dir)
      MERGE_WORK_DIR="1"
      shift
      ;;
    --list-targets)
      MODE="list"
      shift
      ;;
    --list-targets-json)
      MODE="list-json"
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "Error: unknown argument '$1'" >&2
      usage >&2
      exit 2
      ;;
  esac
done

now_ms() {
  python3 -c 'import time; print(int(time.monotonic() * 1000))'
}

discover_declared_targets() {
  python3 - "${REPO_ROOT}/tests/fuzz" "${TARGET_FILTER}" <<'PY'
import pathlib, re, sys

fuzz_root = pathlib.Path(sys.argv[1])
target_filter = sys.argv[2]
pattern = re.compile(r"octarine_add_fuzz_target\s*\(\s*([A-Za-z0-9_]+)")
targets = []
for cmake_file in sorted(fuzz_root.rglob("CMakeLists.txt")):
    text = cmake_file.read_text(encoding="utf-8", errors="ignore")
    for match in pattern.finditer(text):
        name = match.group(1)
        if name == "fuzz_smoke":
            continue
        if name not in targets:
            targets.append(name)
targets.sort()
if target_filter and target_filter != "all":
    if target_filter not in targets:
        sys.stderr.write(f"Error: requested target '{target_filter}' not found in {targets}\n")
        sys.exit(1)
    targets = [target_filter]
for t in targets:
    print(t)
PY
}

if [ "${MODE}" = "list" ]; then
  discover_declared_targets
  exit 0
fi

if [ "${MODE}" = "list-json" ]; then
  discover_declared_targets | python3 -c 'import json, sys; print(json.dumps([l.strip() for l in sys.stdin if l.strip()]))'
  exit 0
fi

resolve_corpus_dir() {
  local target="$1"
  local direct="${REPO_ROOT}/tests/fuzz/${target}/corpus"
  local subsys="${REPO_ROOT}/tests/fuzz/fuzz_subsystems/corpus/${target}"
  if [ -d "${direct}" ]; then
    printf '%s\n' "${direct}"
  elif [ -d "${subsys}" ]; then
    printf '%s\n' "${subsys}"
  else
    printf '\n'
  fi
}

resolve_dict_file() {
  local target="$1"
  local exact="${REPO_ROOT}/tests/fuzz/${target}/${target}.dict"
  local subsys="${REPO_ROOT}/tests/fuzz/fuzz_subsystems/${target}.dict"
  if [ -f "${exact}" ]; then
    printf '%s\n' "${exact}"
    return
  fi
  if [ -d "${REPO_ROOT}/tests/fuzz/${target}" ]; then
    local found
    found="$(find "${REPO_ROOT}/tests/fuzz/${target}" -maxdepth 1 -type f -name '*.dict' | sort | head -n 1 || true)"
    if [ -n "${found}" ]; then
      printf '%s\n' "${found}"
      return
    fi
  fi
  if [ -f "${subsys}" ]; then
    printf '%s\n' "${subsys}"
    return
  fi
  printf '\n'
}

export UBSAN_OPTIONS="${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}"
export ASAN_OPTIONS="${ASAN_OPTIONS:-halt_on_error=1:detect_leaks=0}"

FUZZ_BIN_DIR="${BUILD_DIR}/bin/fuzz"
if [ ! -d "${FUZZ_BIN_DIR}" ]; then
  echo "Error: fuzz binary directory not found at '${FUZZ_BIN_DIR}'." >&2
  echo "Build fuzzers first: cmake --preset clang-fuzz && cmake --build --preset clang-fuzz --target octarine_all_fuzzers" >&2
  exit 1
fi

run_replay() {
  local targets=()
  if [ -n "${TARGET_FILTER}" ] && [ "${TARGET_FILTER}" != "all" ]; then
    if [ ! -x "${FUZZ_BIN_DIR}/${TARGET_FILTER}" ]; then
      echo "Error: fuzz binary '${FUZZ_BIN_DIR}/${TARGET_FILTER}' not found or not executable." >&2
      exit 1
    fi
    targets=("${TARGET_FILTER}")
  else
    while IFS= read -r bin_path; do
      [ -n "${bin_path}" ] || continue
      targets+=("$(basename "${bin_path}")")
    done < <(find "${FUZZ_BIN_DIR}" -maxdepth 1 -type f -perm -u+x -name 'fuzz_*' | sort)
  fi

  if [ "${#targets[@]}" -eq 0 ]; then
    echo "Error: no executable fuzz_* binaries found in '${FUZZ_BIN_DIR}'." >&2
    exit 1
  fi

  local total_start_ms
  total_start_ms="$(now_ms)"
  local replayed=0

  echo "[fuzz-replay] Binary dir: ${FUZZ_BIN_DIR}"
  echo "[fuzz-replay] UBSAN_OPTIONS=${UBSAN_OPTIONS}"
  echo "[fuzz-replay] ASAN_OPTIONS=${ASAN_OPTIONS}"

  for target in "${targets[@]}"; do
    local bin="${FUZZ_BIN_DIR}/${target}"
    local corpus
    corpus="$(resolve_corpus_dir "${target}")"
    local start_ms
    start_ms="$(now_ms)"

    if [ -n "${corpus}" ]; then
      local rel_corpus="${corpus#${REPO_ROOT}/}"
      echo "[fuzz-replay] Replaying ${target} (${rel_corpus})..."
      "${bin}" -runs=0 "${corpus}"
    elif [ "${target}" = "fuzz_smoke" ]; then
      echo "[fuzz-replay] Running smoke target ${target} (-runs=1)..."
      "${bin}" -runs=1
    else
      echo "Error: no checked-in seed corpus directory found for '${target}'." >&2
      echo "Expected tests/fuzz/${target}/corpus or tests/fuzz/fuzz_subsystems/corpus/${target}." >&2
      exit 1
    fi

    local end_ms elapsed_ms
    end_ms="$(now_ms)"
    elapsed_ms=$((end_ms - start_ms))
    printf '[fuzz-replay] PASS %-24s (%d.%03ds)\n' "${target}" $((elapsed_ms / 1000)) $((elapsed_ms % 1000))
    replayed=$((replayed + 1))
  done

  local total_end_ms total_elapsed_ms
  total_end_ms="$(now_ms)"
  total_elapsed_ms=$((total_end_ms - total_start_ms))
  printf '[fuzz-replay] ALL %d target(s) PASSED in %d.%03ds.\n' \
    "${replayed}" $((total_elapsed_ms / 1000)) $((total_elapsed_ms % 1000))
}

run_fuzz() {
  if [ -z "${TARGET_FILTER}" ] || [ "${TARGET_FILTER}" = "all" ]; then
    echo "Error: --mode fuzz requires a specific --target <name>." >&2
    exit 2
  fi

  local bin="${FUZZ_BIN_DIR}/${TARGET_FILTER}"
  if [ ! -x "${bin}" ]; then
    echo "Error: fuzz binary '${bin}' not found or not executable." >&2
    exit 1
  fi

  local work_dir="${WORK_DIR:-/tmp/octarine_fuzz_work/${TARGET_FILTER}}"
  local artifact_dir="${ARTIFACT_DIR:-/tmp/octarine_fuzz_artifacts/${TARGET_FILTER}}"
  work_dir="$(strip_trailing_slashes "${work_dir}")"
  artifact_dir="$(strip_trailing_slashes "${artifact_dir}")"
  mkdir -p "${work_dir}" "${artifact_dir}"

  local seed_corpus dict_file
  seed_corpus="$(resolve_corpus_dir "${TARGET_FILTER}")"
  dict_file="$(resolve_dict_file "${TARGET_FILTER}")"

  local args=(
    "-max_total_time=${MAX_TOTAL_TIME}"
    "-timeout=${TIMEOUT_SEC}"
    "-rss_limit_mb=${RSS_LIMIT_MB}"
    "-print_final_stats=1"
    "-artifact_prefix=${artifact_dir}/"
  )
  if [ -n "${dict_file}" ]; then
    args+=("-dict=${dict_file}")
  fi
  args+=("${work_dir}")
  if [ -n "${seed_corpus}" ]; then
    args+=("${seed_corpus}")
  fi

  echo "[fuzz-campaign] Target: ${TARGET_FILTER}"
  echo "[fuzz-campaign] Max time: ${MAX_TOTAL_TIME}s, timeout: ${TIMEOUT_SEC}s, rss_limit_mb: ${RSS_LIMIT_MB}"
  echo "[fuzz-campaign] Work dir: ${work_dir}"
  echo "[fuzz-campaign] Seed corpus: ${seed_corpus:-<none>}"
  echo "[fuzz-campaign] Dictionary: ${dict_file:-<none>}"
  echo "[fuzz-campaign] Artifact dir: ${artifact_dir}"

  local rc=0
  "${bin}" "${args[@]}" || rc=$?

  if [ "${rc}" -ne 0 ]; then
    echo "[fuzz-campaign] FAIL: ${TARGET_FILTER} exited with status ${rc}." >&2
    local crash_file
    for crash_file in "${artifact_dir}"/crash-*; do
      [ -f "${crash_file}" ] || continue
      local base
      base="$(basename "${crash_file}")"
      echo "[fuzz-campaign] Minimizing crash artifact ${base} (30s budget)..." >&2
      "${bin}" -minimize_crash=1 -max_total_time=30 -timeout="${TIMEOUT_SEC}" \
        -exact_artifact_path="${artifact_dir}/minimized-${base}" "${crash_file}" || true
    done
    exit "${rc}"
  fi

  if [ "${MERGE_WORK_DIR}" = "1" ]; then
    local merged_dir="${work_dir}.merged.$$"
    mkdir -p "${merged_dir}"
    echo "[fuzz-campaign] Compacting discovered corpus in ${work_dir} via -merge=1..."
    if "${bin}" -merge=1 -timeout="${TIMEOUT_SEC}" -rss_limit_mb="${RSS_LIMIT_MB}" "${merged_dir}" "${work_dir}"; then
      rm -rf "${work_dir}"
      mv "${merged_dir}" "${work_dir}"
    else
      rm -rf "${merged_dir}"
    fi
  fi

  echo "[fuzz-campaign] PASS: ${TARGET_FILTER} completed cleanly."
}

case "${MODE}" in
  replay)
    run_replay
    ;;
  fuzz)
    run_fuzz
    ;;
  *)
    echo "Error: unsupported --mode '${MODE}' (expected replay or fuzz)." >&2
    exit 2
    ;;
esac
