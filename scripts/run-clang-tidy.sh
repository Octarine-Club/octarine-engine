#!/usr/bin/env bash
# Standalone whole-tree clang-tidy runner enforcing .clang-tidy WarningsAsErrors.
#
# Runs run-clang-tidy across the engine compilation database (default: build/lint)
# without overriding .clang-tidy Checks or WarningsAsErrors, so local developers and
# CI enforce the exact same 4-wave ratchet while default CMake builds remain fast.
#
# Usage:
#   scripts/run-clang-tidy.sh [OPTIONS] [REGEX ...]
#
# Options:
#   --build-dir <dir>   Build directory containing compile_commands.json (default: build/lint)
#   -j, --jobs <N>      Parallel clang-tidy worker count (default: CPU count)
#   --shard <K/N>       Run only 1-indexed shard K of N (round-robin over sorted matched TUs)
#   -v, --verbose       Print full run-clang-tidy output even on success
#   -h, --help          Show this help message
#
# Positional arguments:
#   REGEX ...           Optional path regex filter(s) forwarded to run-clang-tidy.
#                       Defaults to ^<repo-root>/(src|tests)/ (engine src/ and tests/
#                       only; excludes examples/ and external game modules).
#
# Exit codes:
#   0  All matched translation units passed with 0 repo errors
#   1  One or more clang-tidy WarningsAsErrors or compiler/parse errors detected
#   2  Usage error, missing toolchain, or invalid/PCH compile_commands.json
set -euo pipefail

usage() {
  cat <<'EOF'
Usage: scripts/run-clang-tidy.sh [OPTIONS] [REGEX ...]

Enforce .clang-tidy WarningsAsErrors across the engine using run-clang-tidy.

Options:
  --build-dir <dir>   Directory containing compile_commands.json (default: build/lint)
  -j, --jobs <N>      Number of parallel workers (default: CPU count)
  --shard <K/N>       Run only 1-indexed shard K of N over sorted matched TUs
  -v, --verbose       Print raw run-clang-tidy output on success
  -h, --help          Show this help message and exit

Positional arguments:
  REGEX ...           Optional path regex filter(s) forwarded to run-clang-tidy.
                      Default: ^<repo-root>/(src|tests)/

Prerequisite:
  Configure a non-PCH compilation database first:
    cmake --preset lint -DOCTARINE_ENABLE_LINTING=OFF -DOCTARINE_ENABLE_TESTS=ON
EOF
}

default_jobs() {
  if command -v nproc >/dev/null 2>&1; then
    nproc
  elif command -v sysctl >/dev/null 2>&1; then
    sysctl -n hw.ncpu
  else
    echo 4
  fi
}

orig_pwd="$(pwd)"
build_dir="build/lint"
jobs="$(default_jobs)"
shard_spec=""
verbose=0
filters=()

while [ $# -gt 0 ]; do
  case "$1" in
    -h|--help)
      usage
      exit 0
      ;;
    --build-dir)
      if [ $# -lt 2 ]; then
        echo "run-clang-tidy: --build-dir requires an argument." >&2
        exit 2
      fi
      build_dir="$2"
      shift 2
      ;;
    --build-dir=*)
      build_dir="${1#--build-dir=}"
      shift
      ;;
    -j|--jobs)
      if [ $# -lt 2 ]; then
        echo "run-clang-tidy: $1 requires a numeric argument." >&2
        exit 2
      fi
      jobs="$2"
      shift 2
      ;;
    --jobs=*)
      jobs="${1#--jobs=}"
      shift
      ;;
    -j[0-9]*)
      jobs="${1#-j}"
      shift
      ;;
    --shard)
      if [ $# -lt 2 ]; then
        echo "run-clang-tidy: --shard requires a K/N argument (e.g. 1/4)." >&2
        exit 2
      fi
      shard_spec="$2"
      shift 2
      ;;
    --shard=*)
      shard_spec="${1#--shard=}"
      shift
      ;;
    -v|--verbose)
      verbose=1
      shift
      ;;
    --)
      shift
      while [ $# -gt 0 ]; do
        filters+=("$1")
        shift
      done
      ;;
    -*)
      echo "run-clang-tidy: unknown option '$1' (pass --help for usage)." >&2
      exit 2
      ;;
    *)
      filters+=("$1")
      shift
      ;;
  esac
done

if ! [[ "$jobs" =~ ^[1-9][0-9]*$ ]]; then
  echo "run-clang-tidy: invalid job count '$jobs' (expected a positive integer)." >&2
  exit 2
fi

shard_index=0
shard_total=0
if [ -n "$shard_spec" ]; then
  if ! [[ "$shard_spec" =~ ^([1-9][0-9]*)/([1-9][0-9]*)$ ]]; then
    echo "run-clang-tidy: invalid --shard '$shard_spec' (expected K/N with 1 <= K <= N)." >&2
    exit 2
  fi
  shard_index="${BASH_REMATCH[1]}"
  shard_total="${BASH_REMATCH[2]}"
  if [ "$shard_index" -gt "$shard_total" ]; then
    echo "run-clang-tidy: invalid --shard '$shard_spec' (shard index $shard_index > total $shard_total)." >&2
    exit 2
  fi
fi

repo_root="$(cd "$(git rev-parse --show-toplevel)" && pwd -P)"

# Resolve build_dir relative to the caller's working directory if it exists there,
# otherwise resolve relative to the repository root.
if [[ "$build_dir" != /* ]]; then
  if [ -d "$orig_pwd/$build_dir" ]; then
    build_dir="$(cd "$orig_pwd/$build_dir" && pwd -P)"
  else
    build_dir="$repo_root/$build_dir"
  fi
fi

cd "$repo_root"

compile_db="$build_dir/compile_commands.json"
if [ ! -f "$compile_db" ]; then
  echo "run-clang-tidy: $compile_db not found." >&2
  echo "  Configure a non-PCH compilation database first:" >&2
  echo "    cmake --preset lint -DOCTARINE_ENABLE_LINTING=OFF -DOCTARINE_ENABLE_TESTS=ON" >&2
  exit 2
fi

if grep -q -- '-include-pch' "$compile_db"; then
  echo "run-clang-tidy: $compile_db contains -include-pch flags." >&2
  echo "  clang-tidy cannot reliably parse compiler-specific PCH files." >&2
  echo "  Configure a non-PCH compilation database instead:" >&2
  echo "    cmake --preset lint -DOCTARINE_ENABLE_LINTING=OFF -DOCTARINE_ENABLE_TESTS=ON" >&2
  exit 2
fi

# Platform and toolchain detection.
# macOS (Darwin): prefer Homebrew LLVM because Apple's modern SDK libc++ uses LLVM 19+
# builtins that LLVM 18 cannot parse; add SDK sysroot and libc++ system include flags.
# Linux: prefer LLVM 18 (run-clang-tidy-18 + clang-tidy-18) to match CI's pinned toolchain.
runner=""
tidy_bin=""
extra_args=()

if [[ "$(uname -s)" == "Darwin" ]]; then
  if [ -x /opt/homebrew/opt/llvm/bin/run-clang-tidy ] && [ -x /opt/homebrew/opt/llvm/bin/clang-tidy ]; then
    runner=/opt/homebrew/opt/llvm/bin/run-clang-tidy
    tidy_bin=/opt/homebrew/opt/llvm/bin/clang-tidy
  elif [ -x /usr/local/opt/llvm/bin/run-clang-tidy ] && [ -x /usr/local/opt/llvm/bin/clang-tidy ]; then
    runner=/usr/local/opt/llvm/bin/run-clang-tidy
    tidy_bin=/usr/local/opt/llvm/bin/clang-tidy
  else
    runner="$(command -v run-clang-tidy || true)"
    tidy_bin="$(command -v clang-tidy || true)"
  fi

  if command -v xcrun >/dev/null 2>&1; then
    sdk_path="$(xcrun --show-sdk-path 2>/dev/null || true)"
    if [ -n "$sdk_path" ]; then
      extra_args+=("-extra-arg=-isysroot" "-extra-arg=$sdk_path")
      if [ -d "$sdk_path/usr/include/c++/v1" ]; then
        extra_args+=("-extra-arg=-isystem" "-extra-arg=$sdk_path/usr/include/c++/v1")
      fi
    fi
  fi
else
  if command -v run-clang-tidy-18 >/dev/null 2>&1; then
    runner="$(command -v run-clang-tidy-18)"
  elif [ -f /usr/lib/llvm-18/bin/run-clang-tidy ]; then
    runner=/usr/lib/llvm-18/bin/run-clang-tidy
  elif [ -d /usr/lib/llvm-18 ]; then
    runner="$(find /usr/lib/llvm-18 -name 'run-clang-tidy*' \( -type f -o -type l \) 2>/dev/null | head -1 || true)"
  fi

  if command -v clang-tidy-18 >/dev/null 2>&1; then
    tidy_bin="$(command -v clang-tidy-18)"
  elif [ -x /usr/lib/llvm-18/bin/clang-tidy ]; then
    tidy_bin=/usr/lib/llvm-18/bin/clang-tidy
  fi

  if [ -z "$runner" ] || [ -z "$tidy_bin" ]; then
    fallback_runner="$(command -v run-clang-tidy || true)"
    fallback_tidy="$(command -v clang-tidy || true)"
    if [ -n "$fallback_runner" ] && [ -n "$fallback_tidy" ]; then
      runner="$fallback_runner"
      tidy_bin="$fallback_tidy"
      echo "run-clang-tidy: LLVM 18 not found; using '$runner' + '$tidy_bin'. CI pins clang-tidy-18, so results may differ." >&2
    fi
  fi
fi

if [ -z "$runner" ] || [ -z "$tidy_bin" ]; then
  echo "run-clang-tidy: could not locate both run-clang-tidy and clang-tidy." >&2
  if [[ "$(uname -s)" == "Darwin" ]]; then
    echo "  Install Homebrew LLVM on macOS: brew install llvm" >&2
  else
    echo "  Install LLVM 18 on Linux: sudo apt-get install -y clang-18 clang-tidy-18" >&2
  fi
  exit 2
fi

if ! command -v python3 >/dev/null 2>&1; then
  echo "run-clang-tidy: python3 is required." >&2
  exit 2
fi

if [ ${#filters[@]} -eq 0 ]; then
  # Anchor to repo root so compile_commands.json databases configured with
  # OCTARINE_GAME_MODULE_DIR (e.g. examples/minimal-native-module/tests/) only sweep
  # top-level src/ and tests/.
  repo_root_regex="$(printf '%s' "$repo_root" | sed -e 's/[][\\.^$*+?(){}|]/\\&/g')"
  filters=("^${repo_root_regex}/(src|tests)/")
fi

shard_db_dir=""
cleanup() {
  if [ -n "${shard_db_dir:-}" ] && [ -d "$shard_db_dir" ]; then
    rm -rf "$shard_db_dir"
  fi
}
trap cleanup EXIT

active_build_dir="$build_dir"
if [ "$shard_total" -gt 0 ]; then
  shard_db_dir="$(mktemp -d -t octarine_clang_tidy_shard.XXXXXX)"
  active_build_dir="$shard_db_dir"
fi

# Count matched translation units using the exact same path-resolution and regex-matching
# rules as run-clang-tidy, failing fast if a filter is invalid or matches nothing. When
# --shard K/N is active, write a deterministically sharded compile_commands.json.
counts="$(python3 - "$compile_db" "$shard_index" "$shard_total" "$shard_db_dir" "${filters[@]}" <<'PY'
import json, os, re, sys

db_path = sys.argv[1]
shard_index = int(sys.argv[2])
shard_total = int(sys.argv[3])
shard_db_dir = sys.argv[4]
patterns = sys.argv[5:]
try:
    file_re = re.compile("|".join(patterns))
except re.error as exc:
    sys.stderr.write(f"run-clang-tidy: invalid filter regex: {exc}\n")
    sys.exit(2)

with open(db_path, "r", encoding="utf-8") as f:
    db = json.load(f)

matched = sorted({
    os.path.abspath(os.path.join(e["directory"], e["file"]))
    for e in db
    if file_re.search(os.path.abspath(os.path.join(e["directory"], e["file"])))
})

if shard_total > 0:
    shard_files = {p for i, p in enumerate(matched) if (i % shard_total) == (shard_index - 1)}
    shard_entries = [
        e for e in db
        if os.path.abspath(os.path.join(e["directory"], e["file"])) in shard_files
    ]
    out_db = os.path.join(shard_db_dir, "compile_commands.json")
    with open(out_db, "w", encoding="utf-8") as out:
        json.dump(shard_entries, out)
    print(f"{len(shard_files)} {len(matched)}")
else:
    print(f"{len(matched)} {len(matched)}")
PY
)"

read -r tu_count total_tu_count <<< "$counts"

if [ "$total_tu_count" -eq 0 ]; then
  echo "run-clang-tidy: 0 translation units in $compile_db matched filter(s): ${filters[*]}" >&2
  exit 2
fi

if [ "$tu_count" -eq 0 ]; then
  echo "run-clang-tidy: ok (shard ${shard_spec}: 0/${total_tu_count} TUs, errors: 0, advisory warnings: 0, time: 0s)"
  exit 0
fi

runner_cmd=("$runner")
if [ ! -x "$runner" ]; then
  runner_cmd=(python3 "$runner")
fi

# Run run-clang-tidy, stream compact per-TU progress in real time, and classify all output
# for repo errors, WarningsAsErrors triggers, tool failures, third-party /vcpkg_installed/
# frontend quirks, and advisory warnings.
python3 - "$repo_root" "$tu_count" "$total_tu_count" "$shard_spec" "$jobs" "$verbose" \
  "${runner_cmd[@]}" \
  -p "$active_build_dir" \
  -j "$jobs" \
  -clang-tidy-binary "$tidy_bin" \
  ${extra_args[@]+"${extra_args[@]}"} \
  "${filters[@]}" <<'PY'
import os
import re
import subprocess
import sys
import time

repo_root = sys.argv[1]
tu_count = int(sys.argv[2])
total_tu_count = int(sys.argv[3])
shard_spec = sys.argv[4]
jobs = int(sys.argv[5])
verbose = sys.argv[6] == "1"
cmd = sys.argv[7:]

shard_label = f"shard {shard_spec}, " if shard_spec else ""
print(
    f"run-clang-tidy: sweeping {tu_count}/{total_tu_count} TUs "
    f"({shard_label}jobs: {jobs})...",
    flush=True,
)

env = os.environ.copy()
env["PYTHONUNBUFFERED"] = "1"

start_time = time.monotonic()
proc = subprocess.Popen(
    cmd,
    stdout=subprocess.PIPE,
    stderr=subprocess.STDOUT,
    text=True,
    encoding="utf-8",
    errors="replace",
    env=env,
)

tu_line_re = re.compile(
    r"^(?:\[\d+/\d+\](?:\[[^\]]+\])?\s+)?\S*clang-tidy\S*\s+.*?\s(\S+\.(?:c|cc|cpp|cxx|mm?))$"
)
repo_prefix = repo_root.rstrip("/") + "/"
lines = []
completed = 0

assert proc.stdout is not None
for raw_line in proc.stdout:
    line = raw_line.rstrip("\r\n")
    lines.append(line)
    m_tu = tu_line_re.match(line)
    if m_tu:
        completed += 1
        rel_path = m_tu.group(1)
        if rel_path.startswith(repo_prefix):
            rel_path = rel_path[len(repo_prefix):]
        elapsed_now = int(time.monotonic() - start_time)
        print(
            f"run-clang-tidy: [{completed}/{tu_count}] ({elapsed_now}s) {rel_path}",
            flush=True,
        )

runner_rc = proc.wait()
elapsed_sec = int(time.monotonic() - start_time)

diag_error_re = re.compile(r"^([^\s]+):(\d+):(\d+): (?:fatal )?error:")
bare_error_re = re.compile(r"^(?:fatal )?error:")
werror_re = re.compile(r"\b\d+ warnings? treated as errors?\b")
advisory_warn_re = re.compile(r"^([^\s]+):(\d+):(\d+): warning:")
infra_error_re = re.compile(
    r"(Unable to run clang-tidy\.|"
    r"terminated by signal|"
    r"Traceback \(most recent call last\):|"
    r"LLVM ERROR:|"
    r"Error parsing |"
    r"YAML:\d+:\d+: error:)"
)

repo_errors = []
repo_errors_seen = set()
vcpkg_diag_errors = []
vcpkg_diag_seen = set()
werror_lines = []
infra_errors = []
advisory_warnings = set()

for line in lines:
    if infra_error_re.search(line):
        infra_errors.append(line)

    if werror_re.search(line):
        werror_lines.append(line)

    m_err = diag_error_re.match(line)
    if m_err:
        path = m_err.group(1)
        is_vcpkg_clang_diag = (
            "/vcpkg_installed/" in path
            and "[clang-diagnostic-" in line
            and "-warnings-as-errors" not in line
        )
        if is_vcpkg_clang_diag:
            if line not in vcpkg_diag_seen:
                vcpkg_diag_seen.add(line)
                vcpkg_diag_errors.append(line)
        else:
            if line not in repo_errors_seen:
                repo_errors_seen.add(line)
                repo_errors.append(line)
        continue

    if bare_error_re.match(line) and "/vcpkg_installed/" not in line:
        if line not in repo_errors_seen:
            repo_errors_seen.add(line)
            repo_errors.append(line)
        continue

    m_warn = advisory_warn_re.match(line)
    if m_warn and "/vcpkg_installed/" not in m_warn.group(1):
        advisory_warnings.add(line)

# Fail on any repo error, WarningsAsErrors trigger, tool/infra failure, or any non-zero
# exit code from run-clang-tidy that is not solely explained by known third-party
# /vcpkg_installed/ [clang-diagnostic-*] quirks (e.g. sol2 3.5.0 under clang-18).
unexplained_nonzero = runner_rc != 0 and len(vcpkg_diag_errors) == 0
failed = bool(repo_errors or werror_lines or infra_errors or unexplained_nonzero)

if failed:
    if repo_errors or infra_errors:
        for line in repo_errors:
            print(line)
        for line in infra_errors:
            if line not in repo_errors_seen:
                print(line)
    else:
        # Non-zero exit without matched error lines: print captured output for diagnosis.
        for line in lines:
            print(line)

    sys.stderr.write(
        f"run-clang-tidy: FAILED "
        f"({shard_label}TUs: {tu_count}, errors: {len(repo_errors)}, "
        f"advisory warnings: {len(advisory_warnings)}, "
        f"time: {elapsed_sec}s, runner exit: {runner_rc})\n"
    )
    sys.exit(runner_rc if runner_rc != 0 else 1)

if verbose:
    for line in lines:
        print(line)

if vcpkg_diag_errors:
    print(
        f"run-clang-tidy: note: ignored {len(vcpkg_diag_errors)} third-party "
        f"/vcpkg_installed/ [clang-diagnostic-*] error(s) with 0 repo errors."
    )

print(
    f"run-clang-tidy: ok "
    f"({shard_label}TUs: {tu_count}, errors: 0, "
    f"advisory warnings: {len(advisory_warnings)}, "
    f"time: {elapsed_sec}s)"
)
PY
