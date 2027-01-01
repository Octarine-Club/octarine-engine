#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Octarine Club
# SPDX-License-Identifier: MIT
"""Diff-Coverage Auditor for Octarine Engine.

Computes code coverage on newly added or modified lines in src/ against a git
merge-base or reference commit using an LCOV tracefile from llvm-cov.
"""

import argparse
import os
import re
import subprocess
import sys

CPP_EXTENSIONS = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx"}


def parse_git_diff_hunks(base_ref, filter_dir="src/"):
    """Returns a dict mapping normalized relative filepath -> set of modified line numbers."""
    cmd = ["git", "diff", "-U0", base_ref, "--", filter_dir]
    try:
        res = subprocess.run(cmd, capture_output=True, text=True, check=True)
    except subprocess.CalledProcessError:
        cmd = ["git", "diff", "-U0", f"{base_ref}...HEAD", "--", filter_dir]
        res = subprocess.run(cmd, capture_output=True, text=True, check=True)

    diff_lines = res.stdout.splitlines()
    changed_lines_by_file = {}
    current_file = None

    hunk_regex = re.compile(r"^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@")

    for line in diff_lines:
        if line.startswith("+++ b/"):
            current_file = os.path.normpath(line[6:])
            if current_file not in changed_lines_by_file:
                changed_lines_by_file[current_file] = set()
        elif line.startswith("@@ ") and current_file:
            m = hunk_regex.match(line)
            if m:
                start = int(m.group(1))
                count = int(m.group(2)) if m.group(2) is not None else 1
                for l_num in range(start, start + count):
                    changed_lines_by_file[current_file].add(l_num)

    return changed_lines_by_file


def parse_lcov_data(lcov_path):
    """Parses LCOV format file and returns dict: filepath -> {line_num: max_count}."""
    file_coverage = {}
    current_file = None
    with open(lcov_path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if line.startswith("SF:"):
                current_file = os.path.normpath(line[3:])
                if current_file not in file_coverage:
                    file_coverage[current_file] = {}
            elif line.startswith("DA:") and current_file:
                parts = line[3:].split(",")
                if len(parts) >= 2:
                    try:
                        l_num = int(parts[0])
                        count = int(parts[1])
                        prev = file_coverage[current_file].get(l_num, 0)
                        file_coverage[current_file][l_num] = max(prev, count)
                    except ValueError:
                        continue
            elif line == "end_of_record":
                current_file = None
    return file_coverage


_HEX_DIGITS = frozenset("0123456789abcdefABCDEF")
_RAW_STRING_PREFIXES = frozenset(("", "u", "U", "L", "u8"))


def _is_digit_separator(source, idx):
    """Return True if source[idx] (a single quote) is a C++14 numeric digit separator."""
    if idx <= 0 or idx + 1 >= len(source):
        return False
    if source[idx - 1] not in _HEX_DIGITS or source[idx + 1] not in _HEX_DIGITS:
        return False
    j = idx - 1
    while j > 0 and (source[j - 1].isalnum() or source[j - 1] in ("'", ".", "_")):
        j -= 1
    if source[j].isdigit():
        return True
    return source[j] == "." and j + 1 < idx and source[j + 1].isdigit()


def _match_raw_string_start(source, idx):
    """If source[idx:] begins a C++ raw string literal `R"delim(`, return (body_start, closing_seq)."""
    n = len(source)
    if source[idx] != "R" or idx + 1 >= n or source[idx + 1] != '"':
        return None
    j = idx
    while j > 0 and (source[j - 1].isalnum() or source[j - 1] == "_"):
        j -= 1
    if source[j:idx] not in _RAW_STRING_PREFIXES:
        return None
    delim_start = idx + 2
    paren_idx = source.find("(", delim_start, min(n, delim_start + 17))
    if paren_idx == -1:
        return None
    delim = source[delim_start:paren_idx]
    if any(c in " \t\r\n\v\f()\\" for c in delim):
        return None
    return paren_idx + 1, f"){delim}\""


def _strip_comments_and_strings_preserving_lines(source):
    """Replace C/C++ comments and string/char literal bodies with spaces, preserving newlines."""
    out = []
    i = 0
    n = len(source)
    while i < n:
        ch = source[i]
        nxt = source[i + 1] if i + 1 < n else ""
        # Line comment
        if ch == "/" and nxt == "/":
            out.append("  ")
            i += 2
            while i < n and source[i] != "\n":
                out.append(" ")
                i += 1
            continue
        # Block comment
        if ch == "/" and nxt == "*":
            out.append("  ")
            i += 2
            while i < n:
                if source[i] == "*" and i + 1 < n and source[i + 1] == "/":
                    out.append("  ")
                    i += 2
                    break
                out.append("\n" if source[i] == "\n" else " ")
                i += 1
            continue
        # Raw string literal: R"delim(...)delim"
        raw_match = _match_raw_string_start(source, i)
        if raw_match is not None:
            body_start, closing = raw_match
            out.append('"')
            out.append(" " * (body_start - i - 1))
            i = body_start
            close_idx = source.find(closing, i)
            end_idx = n if close_idx == -1 else close_idx
            for c in source[i:end_idx]:
                out.append("\n" if c == "\n" else " ")
            if close_idx != -1:
                out.append(" " * (len(closing) - 1))
                out.append('"')
                i = close_idx + len(closing)
            else:
                i = n
            continue
        # C++14 numeric digit separator (e.g. 1'000, 0xFF'AA)
        if ch == "'" and _is_digit_separator(source, i):
            out.append(" ")
            i += 1
            continue
        # String or char literal
        if ch in ('"', "'"):
            quote = ch
            out.append(quote)
            i += 1
            while i < n:
                c = source[i]
                if c == "\\" and i + 1 < n:
                    out.append("\n" if source[i + 1] == "\n" else "  ")
                    i += 2
                    continue
                if c == quote:
                    out.append(quote)
                    i += 1
                    break
                out.append("\n" if c == "\n" else " ")
                i += 1
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def _strip_balanced_call(text, keyword):
    """Remove `keyword(...)` occurrences with balanced parentheses from text."""
    pattern = re.compile(rf"\b{keyword}\s*\(")
    while True:
        m = pattern.search(text)
        if not m:
            return text
        depth = 1
        j = m.end()
        while j < len(text) and depth > 0:
            if text[j] == "(":
                depth += 1
            elif text[j] == ")":
                depth -= 1
            j += 1
        text = text[: m.start()] + " " + text[j:]


def _strip_cpp_attributes_and_specifiers(header):
    """Strip C++ [[...]] attributes, alignas(...), and __attribute__((...)) from a header."""
    # Remove C++11 [[...]] attribute blocks.
    cleaned = re.sub(r"\[\[.*?\]\]", " ", header)
    cleaned = _strip_balanced_call(cleaned, "alignas")
    cleaned = _strip_balanced_call(cleaned, "__attribute__")
    return cleaned


def _header_has_top_level_equals(header):
    """Return True if header has an '=' outside (...) / <...> (e.g. variable/array init)."""
    paren = 0
    angle = 0
    i = 0
    n = len(header)
    while i < n:
        ch = header[i]
        if ch == "(":
            paren += 1
        elif ch == ")" and paren > 0:
            paren -= 1
        elif ch == "<":
            angle += 1
        elif ch == ">" and angle > 0:
            angle -= 1
        elif ch == "=" and paren == 0 and angle == 0:
            # Ignore operator==, !=, <=, >=, =>
            prev_ch = header[i - 1] if i > 0 else ""
            next_ch = header[i + 1] if i + 1 < n else ""
            if prev_ch not in ("=", "!", "<", ">") and next_ch != "=":
                return True
        i += 1
    return False


def _header_starts_function_body(header):
    """Heuristic: return True when C++ text before '{' introduces a function/method body."""
    cleaned = _strip_cpp_attributes_and_specifiers(header).strip()
    if not cleaned:
        return False
    # Strip leading template<...> clause to inspect the actual declaration head.
    if cleaned.startswith("template"):
        lt = cleaned.find("<")
        if lt != -1:
            depth = 0
            j = lt
            while j < len(cleaned):
                if cleaned[j] == "<":
                    depth += 1
                elif cleaned[j] == ">":
                    depth -= 1
                    if depth == 0:
                        cleaned = cleaned[j + 1 :].strip()
                        break
                j += 1
    # Pure type/namespace/extern declarations without parameter list cannot be function bodies.
    if ")" not in cleaned:
        return False
    if _header_has_top_level_equals(cleaned):
        return False
    # Reject type/namespace definitions like `struct Foo : Base<decltype(x())>` that lack a
    # parameter list before ':' (unlike `struct Foo MakeFoo(int x)`).
    before_colon = cleaned.split(":", 1)[0]
    if re.match(r"^(?:struct|class|union|enum|namespace)\b", before_colon) and ")" not in before_colon:
        return False
    return True


def _has_executable_tokens(snippet):
    """Return True if a code snippet inside a function body contains executable tokens."""
    s = snippet.strip()
    if not s or s.startswith("#"):
        return False
    # Strip pure structural/control-keyword boilerplate that carries no standalone statement.
    s_no_braces = re.sub(r"[{}();,:]", " ", s).strip()
    if not s_no_braces:
        return False
    if s_no_braces in ("else", "do", "try", "default", "public", "private", "protected"):
        return False
    return True


def detect_executable_lines(file_path):
    """Return set of 1-based line numbers containing executable code inside function bodies.

    Used only as a fallback when a modified/added C++ file under src/ is completely absent
    from coverage.lcov (for example, an unlinked .cpp or an uninstantiated header-only system).
    Pure declaration/POD/enum/struct headers return an empty set so they do not false-fail.
    """
    ext = os.path.splitext(file_path)[1].lower()
    if ext not in CPP_EXTENSIONS:
        return set()
    try:
        with open(file_path, "r", encoding="utf-8", errors="replace") as f:
            raw = f.read()
    except OSError:
        return set()

    stripped = _strip_comments_and_strings_preserving_lines(raw)
    lines = stripped.splitlines()

    executable_lines = set()
    scope_stack = []  # entries: "func" or "other"
    header_buf = []
    in_preprocessor_continuation = False

    for line_num, line in enumerate(lines, 1):
        trimmed = line.strip()
        if in_preprocessor_continuation:
            in_preprocessor_continuation = trimmed.endswith("\\")
            continue
        if trimmed.startswith("#"):
            in_preprocessor_continuation = trimmed.endswith("\\")
            continue

        in_func_before = "func" in scope_stack
        func_body_fragments = []
        seg_start = 0

        for idx, ch in enumerate(line):
            if ch == "{":
                before = line[seg_start:idx]
                if "func" in scope_stack:
                    func_body_fragments.append(before)
                    scope_stack.append("other")
                else:
                    header_buf.append(before)
                    header_text = " ".join(header_buf)
                    header_buf.clear()
                    if _header_starts_function_body(header_text):
                        scope_stack.append("func")
                    else:
                        scope_stack.append("other")
                seg_start = idx + 1
            elif ch == "}":
                before = line[seg_start:idx]
                if "func" in scope_stack:
                    func_body_fragments.append(before)
                else:
                    header_buf.clear()
                if scope_stack:
                    scope_stack.pop()
                seg_start = idx + 1
            elif ch == ";" and "func" not in scope_stack:
                header_buf.clear()
                seg_start = idx + 1

        tail = line[seg_start:]
        if "func" in scope_stack:
            func_body_fragments.append(tail)
        elif not in_func_before:
            header_buf.append(tail)

        if func_body_fragments and _has_executable_tokens(" ".join(func_body_fragments)):
            executable_lines.add(line_num)

    return executable_lines


def _match_lcov_entry(rel_path, file_coverage):
    """Find matching LCOV line coverage map for a repo-relative path."""
    norm_rel = os.path.normpath(rel_path).replace("\\", "/")
    suffix = "/" + norm_rel
    for path_key, lines in file_coverage.items():
        norm_key = path_key.replace("\\", "/")
        if norm_key == norm_rel or norm_key.endswith(suffix):
            return lines
    return None


def audit_diff_coverage(lcov_path, changed_lines_by_file, threshold=80.0, exclude_pattern=None, source_root="."):
    file_coverage = parse_lcov_data(lcov_path)

    total_diff_executable = 0
    total_diff_covered = 0
    file_results = []

    exclude_regex = re.compile(exclude_pattern) if exclude_pattern else None

    for rel_path, changed_lines in changed_lines_by_file.items():
        if not changed_lines:
            continue
        if exclude_regex and exclude_regex.search(rel_path):
            continue

        matched_lines = _match_lcov_entry(rel_path, file_coverage)
        uninstrumented = False

        if matched_lines:
            file_executable = 0
            file_covered = 0
            uncovered_lines = []

            for l_num in sorted(changed_lines):
                if l_num in matched_lines:
                    file_executable += 1
                    exec_count = matched_lines[l_num]
                    if exec_count > 0:
                        file_covered += 1
                    else:
                        uncovered_lines.append(l_num)
        else:
            # File has no LCOV record (e.g., newly added .cpp not linked into tests or
            # header-only implementation never instantiated). Inspect changed lines for
            # executable statements inside function bodies instead of silently skipping.
            disk_path = os.path.join(source_root, rel_path)
            exec_lines = detect_executable_lines(disk_path)
            uncovered_lines = [l_num for l_num in sorted(changed_lines) if l_num in exec_lines]
            file_executable = len(uncovered_lines)
            file_covered = 0
            uninstrumented = file_executable > 0

        if file_executable > 0:
            total_diff_executable += file_executable
            total_diff_covered += file_covered
            pct = (file_covered / file_executable) * 100.0
            file_results.append({
                "file": rel_path,
                "executable": file_executable,
                "covered": file_covered,
                "pct": pct,
                "uncovered": uncovered_lines,
                "uninstrumented": uninstrumented,
            })

    print("================================================================================")
    print("                      OCTARINE ENGINE DIFF COVERAGE REPORT                      ")
    print("================================================================================")

    if total_diff_executable == 0:
        print("No modified executable lines found in diff. Diff coverage: 100.0% (PASS)")
        return 0

    file_results.sort(key=lambda r: (r["pct"], r["file"]))
    for r in file_results:
        tag = " [uninstrumented/missing from lcov]" if r["uninstrumented"] else ""
        unc_str = f" | Uncovered: {r['uncovered']}" if r["uncovered"] else ""
        print(f"  {r['file']:<50} {r['covered']:>3}/{r['executable']:<3} ({r['pct']:>5.1f}%){tag}{unc_str}")

    overall_pct = (total_diff_covered / total_diff_executable) * 100.0
    print("--------------------------------------------------------------------------------")
    print(f"TOTAL DIFF COVERAGE: {total_diff_covered}/{total_diff_executable} ({overall_pct:.2f}%) [Threshold: {threshold:.1f}%]")
    print("================================================================================")

    if overall_pct < threshold:
        print(f"FAILED: Diff coverage {overall_pct:.2f}% is below required threshold of {threshold:.1f}%", file=sys.stderr)
        return 1

    print("PASS: Diff coverage satisfies quality gate.")
    return 0


def main():
    parser = argparse.ArgumentParser(description="Audit diff code coverage against merge-base.")
    parser.add_argument("--lcov", required=True, help="Path to lcov info file")
    parser.add_argument("--base", default="HEAD~1", help="Base git commit / branch (default: HEAD~1)")
    parser.add_argument("--threshold", type=float, default=80.0, help="Required coverage %% (default: 80.0)")
    parser.add_argument("--filter-dir", default="src/", help="Directory to filter (default: src/)")
    parser.add_argument("--exclude-pattern", default=None, help="Regex pattern of paths to exclude from audit")
    parser.add_argument("--source-root", default=".", help="Repository root for inspecting uninstrumented files")

    args = parser.parse_args()

    changed_lines = parse_git_diff_hunks(args.base, args.filter_dir)
    sys.exit(
        audit_diff_coverage(
            args.lcov,
            changed_lines,
            args.threshold,
            args.exclude_pattern,
            source_root=args.source_root,
        )
    )


if __name__ == "__main__":
    main()
