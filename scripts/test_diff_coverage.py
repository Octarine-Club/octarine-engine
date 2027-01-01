#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Octarine Club
# SPDX-License-Identifier: MIT
"""Unit tests for scripts/diff_coverage.py."""

import contextlib
import io
import os
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import diff_coverage  # noqa: E402


class DiffCoverageTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)

    def tearDown(self):
        self._tmp.cleanup()

    def _write(self, rel_path, content):
        full = self.root / rel_path
        full.parent.mkdir(parents=True, exist_ok=True)
        full.write_text(content, encoding="utf-8")
        return full

    def _run_audit(self, lcov_text, changed_lines_by_file, threshold=80.0, exclude_pattern="src/Debug/Panels"):
        lcov_path = self._write("coverage.lcov", lcov_text)
        stdout = io.StringIO()
        stderr = io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            rc = diff_coverage.audit_diff_coverage(
                str(lcov_path),
                changed_lines_by_file,
                threshold=threshold,
                exclude_pattern=exclude_pattern,
                source_root=str(self.root),
            )
        return rc, stdout.getvalue(), stderr.getvalue()

    def test_passing_diff_meets_threshold(self):
        lcov = (
            "SF:/repo/src/General/Foo.cpp\n"
            "DA:10,5\n"
            "DA:11,5\n"
            "DA:12,5\n"
            "DA:13,5\n"
            "DA:14,0\n"
            "end_of_record\n"
        )
        rc, out, _ = self._run_audit(lcov, {"src/General/Foo.cpp": {10, 11, 12, 13, 14}})
        self.assertEqual(rc, 0)
        self.assertIn("80.00%", out)

    def test_failing_diff_below_threshold(self):
        lcov = (
            "SF:/repo/src/General/Foo.cpp\n"
            "DA:10,1\n"
            "DA:11,0\n"
            "DA:12,0\n"
            "end_of_record\n"
        )
        rc, out, err = self._run_audit(lcov, {"src/General/Foo.cpp": {10, 11, 12}})
        self.assertEqual(rc, 1)
        self.assertIn("33.33%", out)
        self.assertIn("FAILED", err)

    def test_new_uncovered_cpp_missing_from_lcov_fails(self):
        self._write(
            "src/General/BrandNew.cpp",
            "#include <cstdint>\n"
            "int ComputeValue(int x) {\n"
            "  int y = x * 2;\n"
            "  return y + 1;\n"
            "}\n",
        )
        rc, out, err = self._run_audit("", {"src/General/BrandNew.cpp": {1, 2, 3, 4, 5}})
        self.assertEqual(rc, 1)
        self.assertIn("uninstrumented/missing from lcov", out)
        self.assertIn("0/2", out)
        self.assertIn("FAILED", err)

    def test_new_uncovered_header_implementation_missing_from_lcov_fails(self):
        self._write(
            "src/Systems/BrandNewSystem.h",
            "#pragma once\n"
            "class BrandNewSystem {\n"
            " public:\n"
            "  void Update(float dt) {\n"
            "    elapsed_ += dt;\n"
            "    if (elapsed_ > 1.0F) {\n"
            "      elapsed_ = 0.0F;\n"
            "    }\n"
            "  }\n"
            " private:\n"
            "  float elapsed_ = 0.0F;\n"
            "};\n",
        )
        rc, out, err = self._run_audit(
            "",
            {"src/Systems/BrandNewSystem.h": set(range(1, 13))},
        )
        self.assertEqual(rc, 1)
        self.assertIn("uninstrumented/missing from lcov", out)
        self.assertIn("0/3", out)
        self.assertIn("FAILED", err)

    def test_pure_pod_and_declaration_header_missing_from_lcov_passes(self):
        self._write(
            "src/Components/BrandNewComponent.h",
            "#pragma once\n"
            "#include <cstdint>\n"
            "enum class Mode : std::uint8_t {\n"
            "  Idle = 0,\n"
            "  Active = 1,\n"
            "};\n"
            "struct BrandNewComponent {\n"
            "  float x = 0.0F;\n"
            "  float y = 0.0F;\n"
            "  Mode mode = Mode::Idle;\n"
            "};\n"
            "static_assert(sizeof(BrandNewComponent) >= 8);\n",
        )
        rc, out, _ = self._run_audit(
            "",
            {"src/Components/BrandNewComponent.h": set(range(1, 13))},
        )
        self.assertEqual(rc, 0)
        self.assertIn("100.0% (PASS)", out)

    def test_excluded_debug_panel_missing_from_lcov_passes(self):
        self._write(
            "src/Debug/Panels/NewPanel.cpp",
            "void DrawPanel() {\n"
            "  int x = 1;\n"
            "  (void)x;\n"
            "}\n",
        )
        rc, out, _ = self._run_audit(
            "",
            {"src/Debug/Panels/NewPanel.cpp": {1, 2, 3, 4}},
            exclude_pattern="src/Debug/Panels",
        )
        self.assertEqual(rc, 0)
        self.assertIn("100.0% (PASS)", out)

    def test_multi_record_lcov_merges_hits_without_overwriting(self):
        lcov = (
            "SF:/repo/src/General/Foo.cpp\n"
            "DA:10,3\n"
            "DA:11,0\n"
            "end_of_record\n"
            "SF:/repo/src/General/Foo.cpp\n"
            "DA:10,0\n"
            "DA:11,2\n"
            "end_of_record\n"
        )
        rc, out, _ = self._run_audit(lcov, {"src/General/Foo.cpp": {10, 11}})
        self.assertEqual(rc, 0)
        self.assertIn("100.00%", out)

    def test_path_matching_avoids_partial_filename_suffix_collision(self):
        self._write(
            "src/General/Bar.cpp",
            "int BarFn() {\n"
            "  return 42;\n"
            "}\n",
        )
        lcov = (
            "SF:/repo/src/General/FooBar.cpp\n"
            "DA:2,10\n"
            "end_of_record\n"
        )
        rc, out, _ = self._run_audit(lcov, {"src/General/Bar.cpp": {1, 2, 3}})
        self.assertEqual(rc, 1)
        self.assertIn("uninstrumented/missing from lcov", out)

    def test_digit_separators_do_not_swallow_subsequent_lines(self):
        self._write(
            "src/General/Timer.cpp",
            "double ToMillis(double sec) {\n"
            "  const double scaled = sec * 1'000.0;\n"
            "  const int mask = 0xFF'AA;\n"
            "  return scaled + static_cast<double>(mask);\n"
            "}\n",
        )
        rc, out, _ = self._run_audit("", {"src/General/Timer.cpp": {1, 2, 3, 4, 5}})
        self.assertEqual(rc, 1)
        self.assertIn("0/3", out)

    def test_raw_string_literals_preserve_brace_balance(self):
        self._write(
            "src/General/JsonFmt.cpp",
            "const char* FormatPair() {\n"
            '  const char* a = R"("PositionComponent": {"x": )";\n'
            '  const char* b = R"delim("} { ")delim";\n'
            "  return a != nullptr ? a : b;\n"
            "}\n",
        )
        rc, out, _ = self._run_audit("", {"src/General/JsonFmt.cpp": {1, 2, 3, 4, 5}})
        self.assertEqual(rc, 1)
        self.assertIn("0/3", out)

    def test_alignas_and_attributed_pod_structs_are_not_function_bodies(self):
        self._write(
            "src/Components/AlignedComponent.h",
            "#pragma once\n"
            "struct alignas(16) AlignedComponent {\n"
            "  float x = 0.0F;\n"
            "  float y = 0.0F;\n"
            "};\n"
            "alignas(32) struct PrefixAligned {\n"
            "  int value = 1;\n"
            "};\n"
            "struct [[nodiscard]] AttributedPod {\n"
            "  int count = 0;\n"
            "};\n",
        )
        rc, out, _ = self._run_audit("", {"src/Components/AlignedComponent.h": set(range(1, 12))})
        self.assertEqual(rc, 0)
        self.assertIn("100.0% (PASS)", out)

    def test_elaborated_struct_return_function_still_detected(self):
        self._write(
            "src/General/Factory.h",
            "struct Widget { int x = 0; };\n"
            "struct Widget MakeWidget(int v) {\n"
            "  Widget w{v};\n"
            "  return w;\n"
            "}\n",
        )
        rc, out, _ = self._run_audit("", {"src/General/Factory.h": {1, 2, 3, 4, 5}})
        self.assertEqual(rc, 1)
        self.assertIn("0/2", out)


if __name__ == "__main__":
    unittest.main()
