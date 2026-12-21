#!/usr/bin/env python3
"""Unit tests for scripts/check_licenses.py.

Run with: python3 -m unittest scripts/test_check_licenses.py
"""

from __future__ import annotations

import contextlib
import importlib.util
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_licenses as cl  # noqa: E402


BASE_POLICY = {
    "schema_version": 1,
    "project": {"name": "test-proj", "license": "MIT", "license_file": "LICENSE"},
    "allowed_licenses": [
        "Apache-2.0",
        "BSD-3-Clause",
        "FTL",
        "MIT",
        "Unlicense",
        "Zlib",
    ],
    "allowed_exceptions": ["LLVM-exception"],
    "denied_licenses": [
        "AGPL-3.0-only",
        "GPL-2.0-or-later",
        "GPL-3.0-only",
        "LGPL-2.1-only",
        "LicenseRef-vcpkg-null",
        "NOASSERTION",
    ],
    "package_exceptions": {
        "dbus": {
            "allowed_licenses": ["AFL-2.1"],
            "reason": "Linux-only transitive dep elected under AFL-2.1",
        }
    },
    "ignored_ports": ["vcpkg-cmake"],
    "dev_only_ports": ["benchmark"],
    "overlay_port_dirs": ["vcpkg-overlay-ports"],
    "vendored_roots": ["libs"],
    "vendored_packages": {
        "libs/stb": {
            "name": "stb",
            "license": "MIT OR Unlicense",
            "scope": "shipped",
        }
    },
    "source_scan": {
        "third_party_paths": ["libs/stb/**"],
        "excluded_files": [
            "LICENSES/**",
            "LICENSE",
            "REUSE.toml",
            "license-policy.json",
        ],
        "first_party_holders": ["Octarine Club"],
    },
}

MIT_TEXT = (
    "MIT License\n\nCopyright (c) 2026 Example\n\n"
    "Permission is hereby granted, free of charge, to any person obtaining a copy\n"
)


class SpdxExpressionTests(unittest.TestCase):
    def test_simple_allowed_and_denied(self) -> None:
        ok, elected, _ = cl.check_expression("MIT", "fmt", BASE_POLICY)
        self.assertTrue(ok)
        self.assertEqual(elected, ["MIT"])

        ok, _, detail = cl.check_expression("GPL-3.0-only", "badlib", BASE_POLICY)
        self.assertFalse(ok)
        self.assertIn("denied", detail)

    def test_and_requires_all_terms(self) -> None:
        ok, elected, _ = cl.check_expression(
            "Apache-2.0 AND BSD-3-Clause AND MIT AND Zlib", "sdl3", BASE_POLICY
        )
        self.assertTrue(ok)
        self.assertEqual(elected, ["Apache-2.0", "BSD-3-Clause", "MIT", "Zlib"])

        ok, _, detail = cl.check_expression("MIT AND GPL-3.0-only", "mixed", BASE_POLICY)
        self.assertFalse(ok)
        self.assertIn("GPL-3.0-only", detail)

    def test_or_allows_permissive_branch(self) -> None:
        ok, elected, detail = cl.check_expression(
            "(FTL OR GPL-2.0-or-later)", "freetype", BASE_POLICY
        )
        self.assertTrue(ok)
        self.assertEqual(elected, ["FTL"])
        self.assertIn("elected FTL", detail)

        ok, _, _ = cl.check_expression(
            "(GPL-2.0-or-later OR AGPL-3.0-only)", "copyleft-only", BASE_POLICY
        )
        self.assertFalse(ok)

    def test_package_exception_scoped_to_package(self) -> None:
        ok, elected, _ = cl.check_expression(
            "(AFL-2.1 OR GPL-2.0-or-later)", "dbus", BASE_POLICY
        )
        self.assertTrue(ok)
        self.assertEqual(elected, ["AFL-2.1"])

        ok, _, _ = cl.check_expression(
            "(AFL-2.1 OR GPL-2.0-or-later)", "other-pkg", BASE_POLICY
        )
        self.assertFalse(ok)

        policy_with_denied_exc = json.loads(json.dumps(BASE_POLICY))
        policy_with_denied_exc["package_exceptions"]["alsa"] = {
            "allowed_licenses": ["LGPL-2.1-or-later"],
        }
        ok, elected, _ = cl.check_expression("LGPL-2.1-or-later", "alsa", policy_with_denied_exc)
        self.assertTrue(ok)
        self.assertEqual(elected, ["LGPL-2.1-or-later"])
        ok, _, _ = cl.check_expression("LGPL-2.1-or-later", "other-pkg", policy_with_denied_exc)
        self.assertFalse(ok)

    def test_with_exception_validation_and_malformed(self) -> None:
        ok, elected, _ = cl.check_expression("Apache-2.0 WITH LLVM-exception", "llvm", BASE_POLICY)
        self.assertTrue(ok)
        self.assertEqual(elected, ["Apache-2.0 WITH LLVM-exception"])

        ok, _, detail = cl.check_expression("MIT WITH Custom-Nonfree-exception", "bad", BASE_POLICY)
        self.assertFalse(ok)
        self.assertIn("unapproved", detail)

        ok, _, _ = cl.check_expression("LicenseRef-vcpkg-null", "lua", BASE_POLICY)
        self.assertFalse(ok)

        ok, _, detail = cl.check_expression("(MIT AND", "broken", BASE_POLICY)
        self.assertFalse(ok)
        self.assertIn("invalid SPDX", detail)


class ScannerIntegrationTests(unittest.TestCase):
    def _make_repo(self, tmp: Path) -> None:
        (tmp / "LICENSE").write_text(MIT_TEXT, encoding="utf-8")
        (tmp / "vcpkg.json").write_text(
            json.dumps({"name": "test-proj", "dependencies": [{"name": "fmt"}]}),
            encoding="utf-8",
        )
        stb = tmp / "libs" / "stb"
        stb.mkdir(parents=True)
        (stb / "LICENSE").write_text(MIT_TEXT, encoding="utf-8")

        overlay = tmp / "vcpkg-overlay-ports" / "fmt"
        overlay.mkdir(parents=True)
        (overlay / "vcpkg.json").write_text(
            json.dumps({"name": "fmt", "version": "12.2.1", "license": "MIT"}),
            encoding="utf-8",
        )

    def _add_vcpkg_port(
        self,
        vcpkg_dir: Path,
        triplet: str,
        port: str,
        version: str,
        license_concluded: str,
        write_copyright: bool = True,
    ) -> None:
        share = vcpkg_dir / triplet / "share" / port
        share.mkdir(parents=True, exist_ok=True)
        spdx = {
            "spdxVersion": "SPDX-2.3",
            "packages": [
                {
                    "SPDXID": "SPDXRef-port",
                    "name": port,
                    "versionInfo": version,
                    "licenseConcluded": license_concluded,
                    "licenseDeclared": "NOASSERTION",
                }
            ],
        }
        (share / "vcpkg.spdx.json").write_text(json.dumps(spdx), encoding="utf-8")
        if write_copyright:
            (share / "copyright").write_text(f"{port} copyright text\n", encoding="utf-8")

    def test_clean_repo_passes_and_emits_sbom(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._make_repo(root)
            vcpkg_dir = root / "build" / "vcpkg_installed"
            self._add_vcpkg_port(vcpkg_dir, "arm64-osx", "fmt", "12.2.1", "MIT")
            self._add_vcpkg_port(vcpkg_dir, "arm64-osx", "benchmark", "1.9.5", "Apache-2.0")
            self._add_vcpkg_port(vcpkg_dir, "arm64-osx", "vcpkg-cmake", "2025", "MIT")

            policy_path = root / "license-policy.json"
            policy_path.write_text(json.dumps(BASE_POLICY), encoding="utf-8")
            sbom_path = root / "out" / "sbom.cdx.json"

            with contextlib.redirect_stdout(io.StringIO()):
                rc = cl.main(
                    [
                        "--repo-root",
                        str(root),
                        "--policy",
                        str(policy_path),
                        "--vcpkg-dir",
                        str(vcpkg_dir),
                        "--require-vcpkg",
                        "--sbom",
                        str(sbom_path),
                        "--json",
                    ]
                )
            self.assertEqual(rc, 0)
            sbom = json.loads(sbom_path.read_text(encoding="utf-8"))
            self.assertEqual(sbom["bomFormat"], "CycloneDX")
            names = {c["name"] for c in sbom["components"]}
            self.assertEqual(names, {"stb", "fmt", "benchmark"})

    def test_unregistered_vendored_dir_and_loose_file_fail(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._make_repo(root)
            rogue = root / "libs" / "rogue_lib"
            rogue.mkdir(parents=True)
            (rogue / "LICENSE").write_text(MIT_TEXT, encoding="utf-8")
            (root / "libs" / "loose_header.h").write_text("// rogue\n", encoding="utf-8")

            _, violations = cl.check_vendored_packages(root, BASE_POLICY)
            self.assertTrue(any("Unregistered vendored directory 'libs/rogue_lib'" in v for v in violations))
            self.assertTrue(any("Unregistered vendored file 'libs/loose_header.h'" in v for v in violations))

    def test_vendored_license_content_mismatch_fails(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._make_repo(root)
            (root / "libs" / "stb" / "LICENSE").write_text(
                "GNU General Public License version 3\n", encoding="utf-8"
            )

            _, violations = cl.check_vendored_packages(root, BASE_POLICY)
            self.assertTrue(any("disallowed license text" in v for v in violations))

    def test_null_overlay_license_fails(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._make_repo(root)
            lua = root / "vcpkg-overlay-ports" / "lua"
            lua.mkdir(parents=True)
            (lua / "vcpkg.json").write_text(
                json.dumps({"name": "lua", "version": "5.5.1", "license": None}),
                encoding="utf-8",
            )

            _, violations, _ = cl.check_overlay_ports(root, BASE_POLICY)
            self.assertTrue(any("Overlay port 'lua'" in v for v in violations))

    def test_missing_copyright_or_copyleft_port_fails(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._make_repo(root)
            vcpkg_dir = root / "build" / "vcpkg_installed"
            self._add_vcpkg_port(vcpkg_dir, "arm64-osx", "fmt", "12.2.1", "MIT", write_copyright=False)
            self._add_vcpkg_port(vcpkg_dir, "arm64-osx", "gpllib", "1.0.0", "GPL-3.0-only")

            _, violations, _ = cl.check_vcpkg_ports(vcpkg_dir, root, BASE_POLICY)
            self.assertTrue(any("missing share/fmt/copyright" in v for v in violations))
            self.assertTrue(any("gpllib@1.0.0" in v and "denied" in v for v in violations))

    def test_source_scanner_catches_copyleft_spdx_and_third_party_copyright(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._make_repo(root)
            src = root / "src"
            src.mkdir()
            (src / "Clean.cpp").write_text(
                "// Copyright (c) 2026 Octarine Club\nint x() { return 1; }\n", encoding="utf-8"
            )
            # REUSE-IgnoreStart
            (src / "BadTag.cpp").write_text(
                "// SPDX-License-Identifier: GPL-3.0-only\n", encoding="utf-8"
            )
            # REUSE-IgnoreEnd
            (src / "Copied.cpp").write_text(
                "// Copyright (c) 2020 Some Other Author\n", encoding="utf-8"
            )
            (src / "PastedGpl.cpp").write_text(
                "// This program is free software: you can redistribute it and/or modify\n",
                encoding="utf-8",
            )

            count, violations = cl.scan_source_files(
                root,
                BASE_POLICY,
                explicit_files=["src/Clean.cpp", "src/BadTag.cpp", "src/Copied.cpp", "src/PastedGpl.cpp"],
            )
            self.assertEqual(count, 4)
            self.assertTrue(any("BadTag.cpp" in v and "GPL-3.0-only" in v for v in violations))
            self.assertTrue(any("Copied.cpp" in v and "third-party copyright" in v for v in violations))
            self.assertTrue(any("PastedGpl.cpp" in v and "GPL redistribution clause" in v for v in violations))
            self.assertFalse(any("Clean.cpp" in v for v in violations))

    def test_reuse_toml_and_scancode_validation(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._make_repo(root)
            (root / "REUSE.toml").write_text(
                'version = 1\n\n[[annotations]]\npath = "**"\nprecedence = "closest"\n'
                'SPDX-FileCopyrightText = "2026 Octarine Club"\n'
                'SPDX-License-Identifier = "GPL-3.0-only"\n',
                encoding="utf-8",
            )
            reuse_viols = cl.check_reuse_toml(root, BASE_POLICY)
            self.assertTrue(any("GPL-3.0-only" in v for v in reuse_viols))

            sc_path = root / "scancode.json"
            sc_path.write_text(
                json.dumps(
                    {
                        "files": [
                            {
                                "path": "src/Clean.cpp",
                                "type": "file",
                                "detected_license_expression_spdx": "MIT",
                                "copyrights": [{"copyright": "Copyright (c) 2026 Octarine Club"}],
                            },
                            {
                                "path": "src/Violation.cpp",
                                "type": "file",
                                "detected_license_expression_spdx": "LGPL-2.1-only",
                                "copyrights": [{"copyright": "Copyright (c) 2024 Someone Else"}],
                            },
                        ]
                    }
                ),
                encoding="utf-8",
            )
            scanned, sc_viols = cl.check_scancode_report(sc_path, BASE_POLICY)
            self.assertEqual(scanned, 2)
            self.assertTrue(any("Violation.cpp" in v and "LGPL-2.1-only" in v for v in sc_viols))
            self.assertTrue(any("Violation.cpp" in v and "third-party copyright" in v for v in sc_viols))
            self.assertFalse(any("Clean.cpp" in v for v in sc_viols))

    def test_dot_prefixed_paths_and_glob_exceptions(self) -> None:
        policy = json.loads(json.dumps(BASE_POLICY))
        policy["package_exceptions"][".github/workflows/package.yml"] = {
            "allowed_licenses": ["JSON"],
        }
        policy["package_exceptions"]["libs/stb/**"] = {
            "allowed_licenses": ["LicenseRef-scancode-public-domain"],
        }
        with tempfile.TemporaryDirectory() as td:
            sc_path = Path(td) / "scancode.json"
            sc_path.write_text(
                json.dumps(
                    {
                        "files": [
                            {
                                "path": ".github/workflows/package.yml",
                                "type": "file",
                                "detected_license_expression_spdx": "MIT AND JSON",
                            },
                            {
                                "path": "libs/stb/stb_image.h",
                                "type": "file",
                                "detected_license_expression_spdx": "LicenseRef-scancode-public-domain AND (MIT OR Unlicense)",
                            },
                            {
                                "path": "src/Bad.cpp",
                                "type": "file",
                                "detected_license_expression_spdx": "LicenseRef-scancode-public-domain",
                            },
                        ]
                    }
                ),
                encoding="utf-8",
            )
            scanned, sc_viols = cl.check_scancode_report(sc_path, policy)
            self.assertEqual(scanned, 3)
            self.assertEqual(len(sc_viols), 1)
            self.assertIn("src/Bad.cpp", sc_viols[0])

    def test_shader_tools_notice_staging(self) -> None:
        pst_path = Path(__file__).resolve().parent / "package-shader-tools.py"
        spec = importlib.util.spec_from_file_location("package_shader_tools", pst_path)
        assert spec and spec.loader
        pst = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(pst)

        repo_root = Path(__file__).resolve().parent.parent
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            staging = root / "staging"
            upstream = root / "_slang"
            (upstream / "share" / "doc" / "slang").mkdir(parents=True)
            (upstream / "SDL3-LICENSE.txt").write_text("zlib SDL3\n", encoding="utf-8")
            (upstream / "share" / "doc" / "slang" / "LICENSE").write_text("Apache-2.0\n", encoding="utf-8")

            pst.write_notices(repo_root, staging, notice_dirs=[upstream])
            notices = staging / "THIRD_PARTY_NOTICES"
            for req in (
                "THIRD_PARTY_NOTICES.txt",
                "OctarineEngine-LICENSE.txt",
                "Apache-2.0.txt",
                "MIT.txt",
                "Zlib.txt",
                "spirv-reflect-LICENSE.txt",
            ):
                self.assertTrue((notices / req).is_file(), f"Missing {req}")
                self.assertGreater((notices / req).stat().st_size, 0)
            self.assertTrue((notices / "upstream" / "slang-SDL3-LICENSE.txt").is_file())
            self.assertTrue((notices / "upstream" / "slang-share_doc_slang_LICENSE").is_file())

    def test_platform_matches_triplet_does_not_bleed_host_os(self) -> None:
        with mock.patch("platform.system", return_value="Darwin"):
            self.assertFalse(cl._platform_matches_triplet("osx", "arm64-android"))
            self.assertFalse(cl._platform_matches_triplet("linux", "arm64-android"))
            self.assertFalse(cl._platform_matches_triplet("windows", "arm64-android"))
            self.assertFalse(cl._platform_matches_triplet("!android", "arm64-android"))
            self.assertTrue(cl._platform_matches_triplet("android", "arm64-android"))
            self.assertTrue(cl._platform_matches_triplet("windows", "x64-windows"))
            self.assertFalse(cl._platform_matches_triplet("osx", "x64-windows"))

        with mock.patch("platform.system", return_value="Windows"):
            self.assertFalse(cl._platform_matches_triplet("windows", "arm64-android"))
            self.assertFalse(cl._platform_matches_triplet("windows", "x64-linux"))
            self.assertTrue(cl._platform_matches_triplet("linux", "x64-linux"))

        with mock.patch("platform.system", return_value="Linux"):
            self.assertFalse(cl._platform_matches_triplet("linux", "arm64-osx"))
            self.assertTrue(cl._platform_matches_triplet("osx", "arm64-osx"))

    def test_empty_explicit_files_scans_zero_files(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._make_repo(root)
            src = root / "src"
            src.mkdir()
            (src / "PastedGpl.cpp").write_text(
                "// This program is free software: you can redistribute it and/or modify\n",
                encoding="utf-8",
            )

            count, violations = cl.scan_source_files(root, BASE_POLICY, explicit_files=[])
            self.assertEqual(count, 0)
            self.assertEqual(violations, [])

    def test_cyclonedx_purl_encoding_scopes_and_overlay_exclusion(self) -> None:
        records = [
            cl.ComponentRecord("libpng", "1.6.59#1", "vcpkg", "shipped", "libpng-2.0", ["libpng-2.0"], True, "ok", triplet="arm64-osx"),
            cl.ComponentRecord("benchmark", "1.9.5", "vcpkg", "dev", "Apache-2.0", ["Apache-2.0"], True, "ok", triplet="arm64-osx"),
            cl.ComponentRecord("spirv-reflect", "vendored", "vendored", "tool", "Apache-2.0", ["Apache-2.0"], True, "ok", path="tools/spirv"),
            cl.ComponentRecord("doxygen-awesome", "vendored", "vendored", "docs", "MIT", ["MIT"], True, "ok", path="docs/theme"),
            cl.ComponentRecord("lua", "5.5.1", "overlay", "overlay", "MIT", ["MIT"], True, "ok", path="vcpkg-overlay-ports/lua"),
        ]
        sbom = cl.build_cyclonedx_sbom(BASE_POLICY, records, ["arm64-osx"])
        by_name = {c["name"]: c for c in sbom["components"]}
        self.assertNotIn("lua", by_name)
        self.assertEqual(by_name["libpng"]["purl"], "pkg:generic/libpng@1.6.59%231")
        self.assertEqual(by_name["libpng"]["scope"], "required")
        self.assertEqual(by_name["benchmark"]["scope"], "optional")
        self.assertEqual(by_name["spirv-reflect"]["scope"], "excluded")
        self.assertEqual(by_name["doxygen-awesome"]["scope"], "excluded")

    def test_extract_scancode_expr_fallbacks(self) -> None:
        self.assertEqual(
            cl._extract_scancode_expr({"detected_license_expression_spdx": "MIT"}),
            "MIT",
        )
        self.assertEqual(
            cl._extract_scancode_expr(
                {
                    "license_detections": [
                        {"license_expression_spdx": "MIT"},
                        {"license_expression_spdx": "Zlib"},
                        {"license_expression_spdx": "MIT"},
                    ]
                }
            ),
            "MIT AND Zlib",
        )
        self.assertEqual(
            cl._extract_scancode_expr({"licenses": [{"spdx_license_key": "BSD-3-Clause"}]}),
            "BSD-3-Clause",
        )
        self.assertEqual(cl._extract_scancode_expr({}), "")

    def test_vcpkg_missing_required_port_and_orphan_copyright(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._make_repo(root)
            (root / "vcpkg.json").write_text(
                json.dumps({"dependencies": [{"name": "fmt"}, {"name": "zlib"}]}),
                encoding="utf-8",
            )
            vcpkg_dir = root / "vcpkg_installed"
            self._add_vcpkg_port(vcpkg_dir, "arm64-osx", "fmt", "12.2.1", "MIT")
            orphan = vcpkg_dir / "arm64-osx" / "share" / "mystery"
            orphan.mkdir(parents=True)
            (orphan / "copyright").write_text("Mystery copyright\n", encoding="utf-8")

            _, violations, _ = cl.check_vcpkg_ports(vcpkg_dir, root, BASE_POLICY)
            self.assertTrue(any("zlib" in v and "missing SPDX metadata" in v for v in violations))
            self.assertTrue(any("mystery" in v and "missing vcpkg.spdx.json" in v for v in violations))

    def test_source_scanner_all_rights_reserved_third_party_and_spdx_clean(self) -> None:
        self.assertEqual(cl._clean_spdx_tag_value("MIT */"), "MIT")
        self.assertEqual(cl._clean_spdx_tag_value("Apache-2.0 WITH LLVM-exception -->"), "Apache-2.0 WITH LLVM-exception")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._make_repo(root)
            (root / "src").mkdir()
            (root / "src" / "Proprietary.cpp").write_text(
                "// Copyright (c) 2026 External Corp. All rights reserved.\n",
                encoding="utf-8",
            )
            (root / "src" / "PermissiveGrant.cpp").write_text(
                "// Copyright (c) 2026 Octarine Club. All rights reserved.\n"
                "// Permission is hereby granted, free of charge, to use this file.\n",
                encoding="utf-8",
            )
            (root / "libs" / "stb" / "third_party.h").write_text(
                "// Copyright (c) 2026 External Corp.\n",
                encoding="utf-8",
            )
            _, violations = cl.scan_source_files(root, BASE_POLICY)
            self.assertTrue(any("Proprietary.cpp" in v and "All rights reserved" in v for v in violations))
            self.assertFalse(any("PermissiveGrant.cpp" in v for v in violations))
            self.assertFalse(any("third_party.h" in v for v in violations))

    def test_verify_license_file_non_copyleft_signature_mismatch(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            lic = Path(td) / "LICENSE"
            lic.write_text("Apache License\nVersion 2.0, January 2004\n", encoding="utf-8")
            err = cl._verify_license_file_text(lic, ["MIT"])
            self.assertIsNotNone(err)
            self.assertIn("MIT", err or "")


if __name__ == "__main__":
    unittest.main()
