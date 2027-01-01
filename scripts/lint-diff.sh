#!/usr/bin/env bash
# Reproduce CI's blocking changed-lines clang-tidy gate locally.
#
# .clang-tidy enforces the 4-wave WarningsAsErrors ratchet whole-tree across src/ and tests/
# (run locally with scripts/run-clang-tidy.sh, enforced in CI by the sharded `clang-tidy` job
# in .github/workflows/build.yml). Remaining advisory checks outside
# WarningsAsErrors (e.g. readability-function-cognitive-complexity, readability-function-size,
# cert-*, clang-analyzer-*) stay non-fatal on untouched legacy lines, while CI ("clang-tidy
# (changed lines, blocking)") blocks every diagnostic - including advisory checks - on lines
# your branch changed. This script runs that exact changed-lines verdict locally so you can
# confirm both clang-tidy gates pass before pushing.
#
# Usage:
#   scripts/lint-diff.sh [BASE_REF] [BUILD_DIR]
#     BASE_REF   git ref to diff against (default: origin/main, then main)
#     BUILD_DIR  dir containing compile_commands.json (default: build/player-debug)
#
# Requires a configured build that emitted compile_commands.json (player-debug matches CI).
# Prefers clang-tidy-18 to match CI's pinned major version; falls back to whatever clang-tidy is on
# PATH with a warning, since diagnostics can differ across clang-tidy versions.
set -euo pipefail

cd "$(git rev-parse --show-toplevel)"

base="${1:-}"
build_dir="${2:-build/player-debug}"

# Resolve a base ref. `git diff A...HEAD` already diffs from the merge-base of A and HEAD, so this
# only ever surfaces your branch's own changes — exactly what CI passes as the PR base.
if [ -z "$base" ]; then
  if git rev-parse --verify --quiet origin/main >/dev/null; then
    base="origin/main"
  elif git rev-parse --verify --quiet main >/dev/null; then
    base="main"
  else
    echo "lint-diff: no origin/main or main found; pass a BASE_REF explicitly." >&2
    exit 2
  fi
fi

if [ ! -f "$build_dir/compile_commands.json" ]; then
  echo "lint-diff: $build_dir/compile_commands.json not found." >&2
  echo "  Configure a build first, e.g.:  cmake --preset player-debug" >&2
  exit 2
fi

# On macOS (Darwin), Apple's modern SDK libc++ uses LLVM 19+ builtins (__builtin_clzg,
# __is_nothrow_convertible) that LLVM 18 cannot parse; prefer Homebrew's clang-tidy there.
# On Linux, prefer clang-tidy-18 to match CI's pinned version.
if [[ "$(uname -s)" == "Darwin" ]] && [ -x /opt/homebrew/opt/llvm/bin/clang-tidy ]; then
  tidy_bin=/opt/homebrew/opt/llvm/bin/clang-tidy
elif [[ "$(uname -s)" == "Darwin" ]] && [ -x /usr/local/opt/llvm/bin/clang-tidy ]; then
  tidy_bin=/usr/local/opt/llvm/bin/clang-tidy
elif command -v clang-tidy-18 >/dev/null 2>&1; then
  tidy_bin=clang-tidy-18
elif command -v clang-tidy >/dev/null 2>&1; then
  tidy_bin=clang-tidy
  echo "lint-diff: clang-tidy-18 not found; using '$tidy_bin'. CI pins clang-tidy-18, so results may differ." >&2
else
  echo "lint-diff: no clang-tidy on PATH. Install clang-tidy-18 (Linux) or brew install llvm (macOS)." >&2
  exit 2
fi

# Exclude tests/fuzz/: build/lint configures with OCTARINE_BUILD_FUZZERS=OFF (libFuzzer headers are
# only available under LLVM Clang with the clang-fuzz preset, not in the standard lint database).
# Include .h/.hpp headers so edits to header-only systems, components, and Lua bindings are gated.
merge_base="$(git merge-base "$base" HEAD 2>/dev/null || echo "$base")"
changed="$(git diff --name-only --diff-filter=ACMR "$merge_base" -- 'src/*' 'tests/*' 'examples/*' | grep -E '\.(cpp|h|hpp)$' | grep -v '^tests/fuzz/' || true)"
if [ -z "$changed" ]; then
  echo "lint-diff: no changed C/C++ source or header files under src/, tests/, or examples/ - nothing to lint."
  exit 0
fi
printf 'lint-diff: tidying changed lines in:\n%s\n' "$(printf '  %s\n' $changed)"

# clang-tidy-diff.py ships inside the llvm-18 toolchain (the apt clang-tidy-18 copy carries the
# -warnings-as-errors flag CI relies on) and Homebrew llvm on macOS. Fall back to the upstream
# `main` copy only when no local copy is installed.
diff_tool=""
diff_tool_is_temp=0
for candidate in \
  /opt/homebrew/opt/llvm/share/clang/clang-tidy-diff.py \
  /usr/local/opt/llvm/share/clang/clang-tidy-diff.py; do
  if [ -f "$candidate" ]; then
    diff_tool="$candidate"
    break
  fi
done
if [ -z "$diff_tool" ]; then
  diff_tool="$(find /usr/lib/llvm-18 /opt/homebrew/Cellar/llvm* -name 'clang-tidy-diff.py' 2>/dev/null | head -1 || true)"
fi
if [ -z "$diff_tool" ]; then
  diff_tool="$(mktemp -t clang-tidy-diff.XXXXXX.py)"
  diff_tool_is_temp=1
  curl -fsSL https://raw.githubusercontent.com/llvm/llvm-project/llvmorg-18.1.8/clang-tools-extra/clang-tidy/tool/clang-tidy-diff.py -o "$diff_tool"
fi

# Guard: never run a clang-tidy-diff.py that lacks -warnings-as-errors — without it, diagnostics on
# changed lines would NOT be promoted to errors and the gate would falsely pass.
if ! grep -q -- '-warnings-as-errors' "$diff_tool"; then
  echo "lint-diff: $diff_tool has no -warnings-as-errors support; it would falsely pass." >&2
  echo "  Install the apt clang-tidy-18 toolchain (provides a compatible clang-tidy-diff.py)." >&2
  exit 2
fi

tidy_dir="$build_dir"
clean_db_dir=""
if grep -q -- '-include-pch' "$build_dir/compile_commands.json"; then
  clean_db_dir="$(mktemp -d -t oct_tidy_db.XXXXXX)"
  python3 -c '
import json, re, sys
with open(sys.argv[1]) as f:
    db = json.load(f)
for entry in db:
    cmd = entry.get("command", "")
    cmd = re.sub(r"-Xclang -include-pch -Xclang \S+\.pch", "", cmd)
    cmd = re.sub(r"-include-pch \S+\.pch", "", cmd)
    entry["command"] = cmd
with open(sys.argv[2], "w") as f:
    json.dump(db, f)
' "$build_dir/compile_commands.json" "$clean_db_dir/compile_commands.json"
  tidy_dir="$clean_db_dir"
fi

cleanup() {
  if [[ -n "$clean_db_dir" && -d "$clean_db_dir" ]]; then
    rm -rf "$clean_db_dir"
  fi
  if [[ $diff_tool_is_temp -eq 1 && -f "${diff_tool:-}" ]]; then
    rm -f "$diff_tool"
  fi
}
trap cleanup EXIT

extra_args=()
if [[ "$(uname -s)" == "Darwin" ]] && command -v xcrun >/dev/null 2>&1; then
  sdk_path="$(xcrun --show-sdk-path 2>/dev/null || true)"
  if [[ -n "$sdk_path" ]]; then
    extra_args+=(-extra-arg="-isysroot" -extra-arg="$sdk_path")
    if [[ -d "$sdk_path/usr/include/c++/v1" ]]; then
      extra_args+=(-extra-arg="-isystem" -extra-arg="$sdk_path/usr/include/c++/v1")
    fi
  fi
fi

# -p1 strips the a/ b/ diff prefixes; -path points at compile_commands.json; the diff's -U0 hunks
# limit diagnostics to touched lines; matching CI (.github/workflows/build.yml), fail on any lint
# finding or [clang-diagnostic-*] compiler/parse error in repo files while excluding third-party
# vcpkg_installed headers.
report="$(git diff -U0 "$merge_base" -- $changed \
  | python3 "$diff_tool" -p1 -j0 -path "$tidy_dir" \
      -clang-tidy-binary "$tidy_bin" ${extra_args[@]+"${extra_args[@]}"} 2>&1)" || true
printf '%s\n' "$report"

findings="$(printf '%s\n' "$report" \
  | grep -E '(^[^ ]+:[0-9]+:[0-9]+: (warning|error):|error:.*\[clang-diagnostic-)' \
  | grep -v '/vcpkg_installed/' || true)"
if [ -n "$findings" ]; then
  echo "lint-diff: clang-tidy reported issues or diagnostic errors on changed lines (see log above)." >&2
  exit 1
fi
echo "lint-diff: ok (no clang-tidy violations on changed lines)"
