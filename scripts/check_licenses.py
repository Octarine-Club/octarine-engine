#!/usr/bin/env python3
"""License compliance policy gate, source scanner, and CycloneDX SBOM generator for Octarine Engine.

Validates:
  1. Repo-root LICENSE file presence and project license policy.
  2. REUSE.toml SPDX annotation expressions (when REUSE.toml exists).
  3. Overlay port vcpkg.json SPDX license declarations (no null/copyleft).
  4. Vendored third-party directories/files (registration in license-policy.json,
     LICENSE file presence, and LICENSE text signature verification).
  5. Installed vcpkg ports via share/<port>/vcpkg.spdx.json + copyright file presence.
  6. Source tree (--scan-source / --files): SPDX-License-Identifier tags, copyleft
     license prose, and unexpected third-party copyright notices.
  7. ScanCode Toolkit JSON reports (--scancode <report.json>).

Run with:
  python3 scripts/check_licenses.py --build-dir build/player-debug --scan-source
  python3 scripts/check_licenses.py --static-only --scan-source
  python3 scripts/check_licenses.py --files src/Foo.cpp
  python3 scripts/check_licenses.py --scancode scancode.json
  python3 scripts/check_licenses.py --build-dir build/player-debug --require-vcpkg --sbom build/player-debug/sbom.cdx.json

Exits 0 on pass, 1 on any policy/compliance violation, 2 on usage/setup error.
"""

from __future__ import annotations

import argparse
import dataclasses
import datetime
import json
import os
import platform
import re
import subprocess
import sys
import urllib.parse
import uuid

try:
    import tomllib
except ModuleNotFoundError:  # pragma: no cover
    tomllib = None  # type: ignore[assignment]
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_POLICY_PATH = REPO_ROOT / "license-policy.json"

DEFAULT_ALLOWED_EXCEPTIONS = frozenset(
    {
        "LLVM-exception",
        "GCC-exception-3.1",
        "Bison-exception-2.2",
        "Autoconf-exception-2.0",
        "Autoconf-exception-3.0",
        "Libtool-exception",
    }
)

BINARY_EXTENSIONS = frozenset(
    {
        ".a",
        ".bin",
        ".bmp",
        ".dll",
        ".dxil",
        ".dylib",
        ".exe",
        ".gif",
        ".icns",
        ".ico",
        ".jar",
        ".jpeg",
        ".jpg",
        ".lib",
        ".mp3",
        ".o",
        ".obj",
        ".ogg",
        ".otf",
        ".pak",
        ".pdf",
        ".png",
        ".so",
        ".spv",
        ".ttf",
        ".wav",
        ".webp",
        ".woff",
        ".woff2",
        ".zip",
    }
)

# Signature checks to verify that a vendored LICENSE file's text matches its declared SPDX ID.
LICENSE_TEXT_SIGNATURES: dict[str, tuple[str, ...]] = {
    "MIT": ("permission is hereby granted, free of charge", "mit license"),
    "MIT-0": ("permission to use, copy, modify, and/or distribute", "mit no attribution"),
    "Apache-2.0": ("apache license", "version 2.0"),
    "Unlicense": ("this is free and unencumbered software released into the public domain", "unlicense"),
    "Zlib": ("altered source versions must be plainly marked", "provided 'as-is'"),
    "BSD-2-Clause": ("redistribution and use in source and binary forms",),
    "BSD-3-Clause": ("redistribution and use in source and binary forms",),
    "ISC": ("permission to use, copy, modify, and/or distribute this software for any purpose",),
    "BSL-1.0": ("boost software license",),
}

# Strong copyleft / incompatible license text patterns (always disallowed unless explicitly permitted).
COPYLEFT_TEXT_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    ("GNU General Public License", re.compile(r"\bGNU\s+General\s+Public\s+License\b", re.I)),
    (
        "GNU Lesser/Library General Public License",
        re.compile(r"\bGNU\s+(?:Lesser|Library)\s+General\s+Public\s+License\b", re.I),
    ),
    ("GNU Affero General Public License", re.compile(r"\bGNU\s+Affero\s+General\s+Public\s+License\b", re.I)),
    ("Mozilla Public License", re.compile(r"\bMozilla\s+Public\s+License\b", re.I)),
    (
        "Creative Commons Attribution-ShareAlike",
        re.compile(r"\bCreative\s+Commons\s+Attribution[- ]ShareAlike\b", re.I),
    ),
    ("Business Source License", re.compile(r"\bBusiness\s+Source\s+License\b", re.I)),
    ("Server Side Public License", re.compile(r"\bServer\s+Side\s+Public\s+License\b", re.I)),
    (
        "GPL redistribution clause",
        re.compile(r"This program is free software:\s+you can redistribute it and/or modify", re.I),
    ),
    ("Proprietary restriction", re.compile(r"\bproprietary\s+and\s+confidential\b", re.I)),
)

# Permissive-only exceptions where "All rights reserved" is legally benign in BSD/FTL notices.
# REUSE-IgnoreStart
_PERMISSIVE_GRANT_RE = re.compile(
    r"(Permission is hereby granted|Redistribution and use in source and binary forms|"
    r"provided 'as-is'|SPDX-License-Identifier:|public domain|FreeType License)",
    re.I,
)
_ALL_RIGHTS_RESERVED_RE = re.compile(r"\bAll\s+rights\s+reserved\b", re.I)

_SPDX_TAG_RE = re.compile(r"SPDX-License-Identifier:\s*([^\r\n]+)")
_COPYRIGHT_LINE_RE = re.compile(
    r"(?:\bCopyright\s*(?:\([cC]\)|©|\d{4})|SPDX-FileCopyrightText:\s*)",
    re.I,
)
# REUSE-IgnoreEnd


# =============================================================================
# Glob Matching Helper
# =============================================================================


def _strip_dot_slash(path_str: str) -> str:
    norm = path_str.replace("\\", "/")
    while norm.startswith("./"):
        norm = norm[2:]
    return norm.lstrip("/")


def _glob_to_regex(pattern: str) -> re.Pattern[str]:
    norm = _strip_dot_slash(pattern)
    parts: list[str] = ["^"]
    i = 0
    n = len(norm)
    while i < n:
        ch = norm[i]
        if ch == "*":
            if i + 1 < n and norm[i + 1] == "*":
                if i + 2 < n and norm[i + 2] == "/":
                    parts.append("(?:.*/)?")
                    i += 3
                else:
                    parts.append(".*")
                    i += 2
            else:
                parts.append("[^/]*")
                i += 1
        elif ch == "?":
            parts.append("[^/]")
            i += 1
        else:
            parts.append(re.escape(ch))
            i += 1
    parts.append("$")
    return re.compile("".join(parts))


def _matches_any(rel_path: str, patterns: list[str]) -> bool:
    norm = _strip_dot_slash(rel_path)
    return any(_glob_to_regex(pat).match(norm) for pat in patterns)


# =============================================================================
# SPDX Expression Parser & Evaluator
# =============================================================================

_TOKEN_RE = re.compile(
    r"\s*(?:"
    r"(?P<LPAREN>\()"
    r"|(?P<RPAREN>\))"
    r"|(?P<WORD>[A-Za-z0-9.+:\-]+)"
    r"|(?P<BAD>.)"
    r")"
)


class SpdxParseError(ValueError):
    """Raised when an SPDX license expression cannot be parsed."""


@dataclasses.dataclass(frozen=True)
class LicenseNode:
    license_id: str
    exception: str | None = None


@dataclasses.dataclass(frozen=True)
class AndNode:
    left: SpdxNode
    right: SpdxNode


@dataclasses.dataclass(frozen=True)
class OrNode:
    left: SpdxNode
    right: SpdxNode


SpdxNode = LicenseNode | AndNode | OrNode


def tokenize_spdx(expr: str) -> list[tuple[str, str]]:
    tokens: list[tuple[str, str]] = []
    pos = 0
    while pos < len(expr):
        m = _TOKEN_RE.match(expr, pos)
        if not m:
            break
        pos = m.end()
        kind = m.lastgroup
        val = m.group(kind) if kind else ""
        if kind == "BAD":
            raise SpdxParseError(f"Unexpected character {val!r} in SPDX expression {expr!r}")
        if kind == "WORD":
            if val in ("AND", "OR", "WITH"):
                tokens.append((val, val))
            else:
                tokens.append(("ID", val))
        elif kind in ("LPAREN", "RPAREN"):
            tokens.append((kind, val))
    return tokens


class _SpdxParser:
    def __init__(self, tokens: list[tuple[str, str]], raw: str) -> None:
        self.tokens = tokens
        self.raw = raw
        self.idx = 0

    def peek(self) -> tuple[str, str] | None:
        return self.tokens[self.idx] if self.idx < len(self.tokens) else None

    def consume(self, expected: str | None = None) -> tuple[str, str]:
        tok = self.peek()
        if tok is None:
            raise SpdxParseError(f"Unexpected end of SPDX expression {self.raw!r}")
        if expected is not None and tok[0] != expected:
            raise SpdxParseError(
                f"Expected {expected}, got {tok[1]!r} in SPDX expression {self.raw!r}"
            )
        self.idx += 1
        return tok

    def parse(self) -> SpdxNode:
        if not self.tokens:
            raise SpdxParseError("Empty SPDX expression")
        node = self.parse_or()
        if self.peek() is not None:
            raise SpdxParseError(
                f"Unexpected trailing token {self.peek()[1]!r} in SPDX expression {self.raw!r}"
            )
        return node

    def parse_or(self) -> SpdxNode:
        node = self.parse_and()
        while (tok := self.peek()) is not None and tok[0] == "OR":
            self.consume("OR")
            node = OrNode(node, self.parse_and())
        return node

    def parse_and(self) -> SpdxNode:
        node = self.parse_atom()
        while (tok := self.peek()) is not None and tok[0] == "AND":
            self.consume("AND")
            node = AndNode(node, self.parse_atom())
        return node

    def parse_atom(self) -> SpdxNode:
        tok = self.peek()
        if tok is None:
            raise SpdxParseError(f"Unexpected end of SPDX expression {self.raw!r}")
        if tok[0] == "LPAREN":
            self.consume("LPAREN")
            node = self.parse_or()
            self.consume("RPAREN")
            return node
        if tok[0] == "ID":
            _, lic_id = self.consume("ID")
            exc: str | None = None
            if (nxt := self.peek()) is not None and nxt[0] == "WITH":
                self.consume("WITH")
                _, exc = self.consume("ID")
            return LicenseNode(lic_id, exc)
        raise SpdxParseError(f"Unexpected token {tok[1]!r} in SPDX expression {self.raw!r}")


def parse_spdx(expr: str) -> SpdxNode:
    return _SpdxParser(tokenize_spdx(expr.strip()), expr).parse()


def evaluate_spdx(
    node: SpdxNode,
    allowed: set[str],
    denied: set[str],
    allowed_exceptions: set[str] | frozenset[str] = DEFAULT_ALLOWED_EXCEPTIONS,
) -> tuple[bool, list[str], list[str]]:
    """Evaluate an SPDX AST against allowed/denied sets.

    Returns (is_allowed, elected_licenses, rejected_licenses).
    """
    if isinstance(node, LicenseNode):
        label = f"{node.license_id} WITH {node.exception}" if node.exception else node.license_id
        if label in denied or node.license_id in denied:
            return False, [], [label]
        if label in allowed:
            return True, [label], []
        if node.license_id in allowed:
            if node.exception is None or node.exception in allowed_exceptions:
                return True, [label], []
        return False, [], [label]

    if isinstance(node, AndNode):
        l_ok, l_elected, l_rej = evaluate_spdx(node.left, allowed, denied, allowed_exceptions)
        r_ok, r_elected, r_rej = evaluate_spdx(node.right, allowed, denied, allowed_exceptions)
        if l_ok and r_ok:
            return True, l_elected + r_elected, []
        return False, [], l_rej + r_rej

    if isinstance(node, OrNode):
        l_ok, l_elected, l_rej = evaluate_spdx(node.left, allowed, denied, allowed_exceptions)
        if l_ok:
            return True, l_elected, []
        r_ok, r_elected, r_rej = evaluate_spdx(node.right, allowed, denied, allowed_exceptions)
        if r_ok:
            return True, r_elected, []
        return False, [], l_rej + r_rej

    raise TypeError(f"Unsupported SPDX node: {type(node)}")


def check_expression(
    expr: str | None,
    package_name: str,
    policy: dict[str, Any],
) -> tuple[bool, list[str], str]:
    """Validate an SPDX expression for a package against license-policy.json.

    Returns (ok, elected_licenses, detail_message).
    """
    if not expr or not isinstance(expr, str) or not expr.strip():
        return False, [], "missing or empty SPDX license expression"

    allowed = set(policy.get("allowed_licenses", []))
    denied = set(policy.get("denied_licenses", []))
    allowed_exceptions = (
        set(policy["allowed_exceptions"])
        if "allowed_exceptions" in policy
        else set(DEFAULT_ALLOWED_EXCEPTIONS)
    )
    exceptions = policy.get("package_exceptions", {})
    norm_pkg = _strip_dot_slash(package_name)
    for exc_key, pkg_exc in exceptions.items():
        if not isinstance(pkg_exc, dict):
            continue
        if exc_key in (package_name, package_name.lower(), norm_pkg) or _glob_to_regex(exc_key).match(norm_pkg):
            pkg_allowed = set(pkg_exc.get("allowed_licenses", []))
            allowed |= pkg_allowed
            denied -= pkg_allowed
            allowed_exceptions |= set(pkg_exc.get("allowed_exceptions", []))

    try:
        ast = parse_spdx(expr)
    except SpdxParseError as exc:
        return False, [], f"invalid SPDX expression: {exc}"

    ok, elected, rejected = evaluate_spdx(ast, allowed, denied, allowed_exceptions)
    if ok:
        if " OR " in expr:
            return True, elected, f"elected {', '.join(elected)}"
        return True, elected, "allowed"

    denied_hits = [r for r in rejected if r in denied or r.split(" WITH ")[0] in denied]
    if denied_hits:
        return False, [], f"denied license(s): {', '.join(denied_hits)}"
    return False, [], f"unapproved license(s): {', '.join(rejected)}"


# =============================================================================
# Data Model
# =============================================================================


@dataclasses.dataclass
class ComponentRecord:
    name: str
    version: str
    origin: str  # "vcpkg", "vendored", "overlay"
    scope: str  # "shipped", "dev", "tool", "docs", "overlay"
    license_expr: str
    elected_licenses: list[str]
    ok: bool
    detail: str
    triplet: str | None = None
    path: str | None = None
    homepage: str | None = None
    has_license_file: bool = True


# =============================================================================
# Policy & Dependency Scanners
# =============================================================================


def load_policy(policy_path: Path) -> dict[str, Any]:
    if not policy_path.is_file():
        raise FileNotFoundError(f"License policy file not found: {policy_path}")
    data = json.loads(policy_path.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or "allowed_licenses" not in data:
        raise ValueError(f"Invalid license policy schema in {policy_path}")
    return data


def check_root_license(repo_root: Path, policy: dict[str, Any]) -> list[str]:
    violations: list[str] = []
    project = policy.get("project", {})
    rel = project.get("license_file", "LICENSE")
    lic_path = repo_root / rel
    if not lic_path.is_file() or lic_path.stat().st_size == 0:
        violations.append(f"Root license file missing or empty: {rel}")
    proj_lic = project.get("license")
    ok, _, detail = check_expression(proj_lic, project.get("name", "project"), policy)
    if not ok:
        violations.append(f"Root project license {proj_lic!r} rejected: {detail}")
    return violations


def check_reuse_toml(repo_root: Path, policy: dict[str, Any]) -> list[str]:
    reuse_path = repo_root / "REUSE.toml"
    if not reuse_path.is_file():
        return []
    if tomllib is None:
        return ["REUSE.toml validation requires Python 3.11+ (stdlib tomllib unavailable)"]
    violations: list[str] = []
    try:
        data = tomllib.loads(reuse_path.read_text(encoding="utf-8"))
    except tomllib.TOMLDecodeError as exc:
        return [f"REUSE.toml invalid TOML: {exc}"]

    if data.get("version") != 1:
        violations.append(f"REUSE.toml must declare version = 1 (got {data.get('version')!r})")

    annotations = data.get("annotations", [])
    if not isinstance(annotations, list):
        return violations + ["REUSE.toml annotations must be a list of tables"]

    for idx, ann in enumerate(annotations, 1):
        if not isinstance(ann, dict):
            violations.append(f"REUSE.toml annotation #{idx} is not a table")
            continue
        expr = ann.get("SPDX-License-Identifier")
        paths = ann.get("path")
        label = ", ".join(paths) if isinstance(paths, list) else str(paths or f"annotation#{idx}")
        ok, _, detail = check_expression(expr, label, policy)
        if not ok:
            violations.append(f"REUSE.toml ({label}): license={expr!r} ({detail})")
    return violations


def check_overlay_ports(
    repo_root: Path,
    policy: dict[str, Any],
) -> tuple[list[ComponentRecord], list[str], dict[str, str]]:
    records: list[ComponentRecord] = []
    violations: list[str] = []
    overlay_licenses: dict[str, str] = {}

    for rel_dir in policy.get("overlay_port_dirs", []):
        base = repo_root / rel_dir
        if not base.is_dir():
            continue
        for manifest in sorted(base.glob("*/vcpkg.json")):
            port_dir = manifest.parent
            rel_path = port_dir.relative_to(repo_root).as_posix()
            try:
                data = json.loads(manifest.read_text(encoding="utf-8"))
            except json.JSONDecodeError as exc:
                violations.append(f"Overlay port {rel_path}/vcpkg.json invalid JSON: {exc}")
                continue
            name = str(data.get("name") or port_dir.name)
            version = str(
                data.get("version")
                or data.get("version-semver")
                or data.get("version-string")
                or data.get("version-date")
                or "unknown"
            )
            lic = data.get("license")
            ok, elected, detail = check_expression(lic, name, policy)
            expr_str = str(lic) if lic is not None else "<null>"
            if ok and isinstance(lic, str):
                overlay_licenses[name.lower()] = lic
            else:
                violations.append(
                    f"Overlay port '{name}' ({rel_path}/vcpkg.json): license={expr_str!r} ({detail})"
                )
            records.append(
                ComponentRecord(
                    name=name,
                    version=version,
                    origin="overlay",
                    scope="overlay",
                    license_expr=expr_str,
                    elected_licenses=elected,
                    ok=ok,
                    detail=detail,
                    path=rel_path,
                    homepage=data.get("homepage"),
                )
            )
    return records, violations, overlay_licenses


def _find_license_file(directory: Path) -> Path | None:
    for pattern in ("LICENSE", "LICENSE.*", "COPYING", "COPYING.*", "COPYRIGHT", "COPYRIGHT.*"):
        matches = sorted(p for p in directory.glob(pattern) if p.is_file() and p.stat().st_size > 0)
        if matches:
            return matches[0]
    return None


def _verify_license_file_text(lic_file: Path, elected: list[str]) -> str | None:
    """Verify a vendored LICENSE file does not contradict its declared policy."""
    text = lic_file.read_text(encoding="utf-8", errors="ignore")
    lower = text.lower()
    elected_prefixes = {e.split("-")[0].upper() for e in elected}

    for label, pat in COPYLEFT_TEXT_PATTERNS:
        if pat.search(text):
            if any(p in elected_prefixes for p in ("GPL", "LGPL", "AGPL", "MPL", "BUSL", "SSPL")):
                continue
            return f"{lic_file.name} contains disallowed license text ({label})"

    if _ALL_RIGHTS_RESERVED_RE.search(text) and not _PERMISSIVE_GRANT_RE.search(text):
        return f"{lic_file.name} contains 'All rights reserved' without a permissive license grant"

    if not elected:
        return None

    checked_any = False
    for lic_id in elected:
        base_id = lic_id.split(" WITH ")[0]
        sigs = LICENSE_TEXT_SIGNATURES.get(base_id)
        if sigs:
            checked_any = True
            if any(sig in lower for sig in sigs):
                return None

    if checked_any:
        return f"{lic_file.name} text does not match expected signature for {', '.join(elected)}"
    return None


def check_vendored_packages(
    repo_root: Path,
    policy: dict[str, Any],
) -> tuple[list[ComponentRecord], list[str]]:
    records: list[ComponentRecord] = []
    violations: list[str] = []

    registered: dict[str, dict[str, Any]] = policy.get("vendored_packages", {})

    for rel_root in policy.get("vendored_roots", []):
        root_dir = repo_root / rel_root
        if not root_dir.is_dir():
            continue
        for child in sorted(root_dir.iterdir()):
            if child.name.startswith(".") or child.name == "__pycache__":
                continue
            rel = child.relative_to(repo_root).as_posix()
            if child.is_dir():
                if rel not in registered:
                    violations.append(
                        f"Unregistered vendored directory '{rel}': add it to vendored_packages in license-policy.json"
                    )
            elif child.is_file():
                if child.name.upper().startswith("README"):
                    continue
                if rel not in registered:
                    violations.append(
                        f"Unregistered vendored file '{rel}': move into a registered directory or register in license-policy.json"
                    )

    for rel, meta in sorted(registered.items()):
        pkg_path = repo_root / rel
        name = str(meta.get("name") or Path(rel).name)
        scope = str(meta.get("scope") or "shipped")
        lic = meta.get("license")
        if not pkg_path.exists():
            violations.append(
                f"Stale vendored_packages entry '{rel}' in license-policy.json (path does not exist)"
            )
            continue

        lic_file: Path | None = None
        if meta.get("license_file"):
            cand = repo_root / str(meta["license_file"])
            if cand.is_file() and cand.stat().st_size > 0:
                lic_file = cand
        elif pkg_path.is_dir():
            lic_file = _find_license_file(pkg_path)
        else:
            lic_file = _find_license_file(pkg_path.parent)

        has_lic_file = lic_file is not None
        ok, elected, detail = check_expression(lic, name, policy)
        if not has_lic_file:
            ok = False
            detail = "missing LICENSE/COPYING file for vendored package"
            violations.append(f"Vendored package '{name}' ({rel}): {detail}")
        elif not ok:
            violations.append(f"Vendored package '{name}' ({rel}): license={lic!r} ({detail})")
        elif lic_file is not None:
            content_err = _verify_license_file_text(lic_file, elected)
            if content_err:
                ok = False
                detail = content_err
                violations.append(f"Vendored package '{name}' ({rel}): {content_err}")

        records.append(
            ComponentRecord(
                name=name,
                version="vendored",
                origin="vendored",
                scope=scope,
                license_expr=str(lic or "<missing>"),
                elected_licenses=elected,
                ok=ok,
                detail=detail,
                path=rel,
                homepage=meta.get("homepage"),
                has_license_file=has_lic_file,
            )
        )

    return records, violations


def _platform_matches_triplet(plat: str, triplet: str) -> bool:
    t = triplet.lower()
    known_os_tokens = ("linux", "windows", "mingw", "osx", "darwin", "android", "ios", "wasm")
    has_os_token = any(tok in t for tok in known_os_tokens)
    sys_name = platform.system()
    if plat == "linux":
        return "linux" in t or (not has_os_token and sys_name == "Linux")
    if plat == "windows":
        return "windows" in t or "mingw" in t or (not has_os_token and sys_name == "Windows")
    if plat == "osx":
        return "osx" in t or "darwin" in t or (not has_os_token and sys_name == "Darwin")
    if plat == "android":
        return "android" in t
    if plat == "!android":
        return "android" not in t
    return True


def _expected_vcpkg_deps(repo_root: Path, triplet: str, ignored: set[str], dev_only: set[str]) -> set[str]:
    manifest = repo_root / "vcpkg.json"
    if not manifest.is_file():
        return set()
    data = json.loads(manifest.read_text(encoding="utf-8"))
    expected: set[str] = set()
    for dep in data.get("dependencies", []):
        if isinstance(dep, str):
            name = dep.lower()
            plat = None
        elif isinstance(dep, dict):
            name = str(dep.get("name", "")).lower()
            plat = dep.get("platform")
        else:
            continue
        if not name or name in ignored or name in dev_only:
            continue
        if plat and not _platform_matches_triplet(str(plat), triplet):
            continue
        expected.add(name)
    return expected


def check_vcpkg_ports(
    vcpkg_installed_dir: Path,
    repo_root: Path,
    policy: dict[str, Any],
    triplet_filter: str | None = None,
    overlay_licenses: dict[str, str] | None = None,
) -> tuple[list[ComponentRecord], list[str], list[str]]:
    records: list[ComponentRecord] = []
    violations: list[str] = []
    triplets_scanned: list[str] = []

    ignored = {p.lower() for p in policy.get("ignored_ports", [])}
    dev_only = {p.lower() for p in policy.get("dev_only_ports", [])}
    overlay_licenses = overlay_licenses or {}

    if not vcpkg_installed_dir.is_dir():
        return records, violations, triplets_scanned

    candidate_triplets = [
        d
        for d in sorted(vcpkg_installed_dir.iterdir())
        if d.is_dir() and d.name != "vcpkg" and (d / "share").is_dir()
    ]
    if triplet_filter:
        candidate_triplets = [d for d in candidate_triplets if d.name == triplet_filter]

    for triplet_dir in candidate_triplets:
        triplet = triplet_dir.name
        triplets_scanned.append(triplet)
        share_dir = triplet_dir / "share"
        found_ports: set[str] = set()

        for spdx_path in sorted(share_dir.glob("*/vcpkg.spdx.json")):
            port_dir = spdx_path.parent
            port_name = port_dir.name
            port_lc = port_name.lower()
            if port_lc in ignored or port_lc.startswith("vcpkg-"):
                continue

            found_ports.add(port_lc)
            try:
                spdx = json.loads(spdx_path.read_text(encoding="utf-8"))
            except json.JSONDecodeError as exc:
                violations.append(f"vcpkg port '{port_name}' ({triplet}): invalid SPDX JSON: {exc}")
                continue

            port_pkg = next(
                (p for p in spdx.get("packages", []) if p.get("SPDXID") == "SPDXRef-port"),
                None,
            )
            if port_pkg is None:
                violations.append(
                    f"vcpkg port '{port_name}' ({triplet}): missing SPDXRef-port package in {spdx_path}"
                )
                continue

            version = str(port_pkg.get("versionInfo") or "unknown")
            concluded = port_pkg.get("licenseConcluded")
            declared = port_pkg.get("licenseDeclared")
            expr = concluded
            if (not expr or expr == "NOASSERTION") and declared and declared != "NOASSERTION":
                expr = declared

            ok, elected, detail = check_expression(expr, port_lc, policy)
            if not ok and expr == "LicenseRef-vcpkg-null" and port_lc in overlay_licenses:
                detail = (
                    f"{detail} (overlay port vcpkg.json now declares {overlay_licenses[port_lc]!r}; "
                    f"reconfigure CMake to refresh cached vcpkg_installed)"
                )

            copyright_file = port_dir / "copyright"
            has_copyright = copyright_file.is_file() and copyright_file.stat().st_size > 0
            if not has_copyright:
                ok = False
                detail = f"{detail}; missing share/{port_name}/copyright file"

            scope = "dev" if port_lc in dev_only else "shipped"
            if not ok:
                violations.append(
                    f"vcpkg port '{port_name}@{version}' ({triplet}): license={expr!r} ({detail})"
                )

            records.append(
                ComponentRecord(
                    name=port_name,
                    version=version,
                    origin="vcpkg",
                    scope=scope,
                    license_expr=str(expr or "<missing>"),
                    elected_licenses=elected,
                    ok=ok,
                    detail=detail,
                    triplet=triplet,
                    path=spdx_path.as_posix(),
                    has_license_file=has_copyright,
                )
            )

        for copyright_path in sorted(share_dir.glob("*/copyright")):
            port_dir = copyright_path.parent
            port_name = port_dir.name
            port_lc = port_name.lower()
            if port_lc in ignored or port_lc.startswith("vcpkg-") or port_lc in found_ports:
                continue
            violations.append(
                f"vcpkg port '{port_name}' ({triplet}): has share/{port_name}/copyright but missing vcpkg.spdx.json"
            )

        expected = _expected_vcpkg_deps(repo_root, triplet, ignored, dev_only)
        missing = sorted(expected - found_ports)
        if missing:
            violations.append(
                f"vcpkg triplet '{triplet}': required vcpkg.json port(s) missing SPDX metadata: {', '.join(missing)}"
            )

    return records, violations, triplets_scanned


# =============================================================================
# Source Content & Copyright Scanner
# =============================================================================


def _source_scan_config(policy: dict[str, Any]) -> tuple[list[str], list[str], list[str]]:
    cfg = policy.get("source_scan", {})
    third_party_paths = list(cfg.get("third_party_paths", list(policy.get("vendored_packages", {}).keys())))
    excluded_files = list(
        cfg.get(
            "excluded_files",
            [
                "LICENSES/**",
                "LICENSE",
                "REUSE.toml",
                "license-policy.json",
                "README.md",
                "cmake/octarine-licenses.cmake",
                "scripts/check_licenses.py",
                "scripts/test_check_licenses.py",
            ],
        )
    )
    first_party_holders = list(cfg.get("first_party_holders", ["Octarine Club"]))
    return third_party_paths, excluded_files, first_party_holders


def _collect_repo_files(repo_root: Path, explicit_files: list[str] | None) -> list[Path]:
    if explicit_files is not None:
        resolved: list[Path] = []
        for raw in explicit_files:
            p = Path(raw)
            full = p.resolve() if p.is_absolute() else (repo_root / p).resolve()
            if full.is_file():
                resolved.append(full)
        return resolved

    try:
        proc = subprocess.run(
            ["git", "-C", str(repo_root), "ls-files", "-z", "--cached", "--others", "--exclude-standard"],
            capture_output=True,
            check=True,
        )
        items = [x.decode("utf-8", errors="replace") for x in proc.stdout.split(b"\x00") if x]
        return [repo_root / rel for rel in items if (repo_root / rel).is_file()]
    except (OSError, subprocess.CalledProcessError):
        skip_dirs = {".git", "node_modules", ".worktrees", ".idea"}
        out: list[Path] = []
        for root, dirs, files in os.walk(repo_root):
            dirs[:] = sorted(d for d in dirs if d not in skip_dirs and not d.startswith("build"))
            for f in sorted(files):
                out.append(Path(root) / f)
        return out


def _is_text_file(path: Path) -> bool:
    if path.suffix.lower() in BINARY_EXTENSIONS:
        return False
    try:
        with path.open("rb") as fh:
            chunk = fh.read(4096)
        return b"\x00" not in chunk
    except OSError:
        return False


def _clean_spdx_tag_value(raw: str) -> str:
    cleaned = raw.strip()
    for suffix in ("*/", "-->", "*/;", ";"):
        if cleaned.endswith(suffix):
            cleaned = cleaned[: -len(suffix)].strip()
    return cleaned


def scan_source_files(
    repo_root: Path,
    policy: dict[str, Any],
    explicit_files: list[str] | None = None,
) -> tuple[int, list[str]]:
    """Scan source files for SPDX tags, copyleft prose, and unexpected copyright notices."""
    repo_root = repo_root.resolve()
    third_party_paths, excluded_files, first_party_holders = _source_scan_config(policy)
    files = _collect_repo_files(repo_root, explicit_files)
    violations: list[str] = []
    scanned = 0

    for full_path in files:
        try:
            rel = full_path.relative_to(repo_root).as_posix()
        except ValueError:
            continue
        if _matches_any(rel, excluded_files):
            continue
        if not _is_text_file(full_path):
            continue

        scanned += 1
        text = full_path.read_text(encoding="utf-8", errors="ignore")
        is_third_party = _matches_any(rel, third_party_paths)

        for lineno, line in enumerate(text.splitlines(), 1):
            m = _SPDX_TAG_RE.search(line)
            if m:
                expr = _clean_spdx_tag_value(m.group(1))
                ok, _, detail = check_expression(expr, rel, policy)
                if not ok:
                    violations.append(
                        f"Source SPDX tag violation in {rel}:{lineno}: {expr!r} ({detail})"
                    )

            if not is_third_party and _COPYRIGHT_LINE_RE.search(line):
                low_line = line.lower()
                if not any(holder.lower() in low_line for holder in first_party_holders):
                    violations.append(
                        f"Unexpected third-party copyright in first-party file {rel}:{lineno}: {line.strip()[:100]}"
                    )

        for label, pat in COPYLEFT_TEXT_PATTERNS:
            if pat.search(text):
                violations.append(f"Disallowed license text ({label}) detected in {rel}")

        if not is_third_party and _ALL_RIGHTS_RESERVED_RE.search(text) and not _PERMISSIVE_GRANT_RE.search(text):
            violations.append(
                f"Restrictive 'All rights reserved' notice without permissive grant in {rel}"
            )

    return scanned, violations


# =============================================================================
# ScanCode Toolkit Report Validator
# =============================================================================


def _extract_scancode_expr(entry: dict[str, Any]) -> str:
    expr = entry.get("detected_license_expression_spdx")
    if isinstance(expr, str) and expr.strip():
        return expr.strip()

    det_exprs: list[str] = []
    for det in entry.get("license_detections", []) or []:
        e = det.get("license_expression_spdx")
        if isinstance(e, str) and e.strip():
            det_exprs.append(e.strip())
    if det_exprs:
        return " AND ".join(dict.fromkeys(f"({e})" if " " in e else e for e in det_exprs))

    legacy = [
        lic.get("spdx_license_key")
        for lic in entry.get("licenses", []) or []
        if isinstance(lic, dict) and lic.get("spdx_license_key")
    ]
    if legacy:
        return " AND ".join(dict.fromkeys(str(k) for k in legacy))
    return ""


def check_scancode_report(
    report_path: Path,
    policy: dict[str, Any],
) -> tuple[int, list[str]]:
    """Validate a ScanCode Toolkit JSON report against license-policy.json."""
    if not report_path.is_file():
        raise FileNotFoundError(f"ScanCode report not found: {report_path}")

    data = json.loads(report_path.read_text(encoding="utf-8"))
    files = data.get("files")
    if not isinstance(files, list):
        raise ValueError(f"Invalid ScanCode JSON (missing files[] array): {report_path}")

    third_party_paths, excluded_files, first_party_holders = _source_scan_config(policy)
    violations: list[str] = []
    scanned = 0

    for entry in files:
        if not isinstance(entry, dict) or entry.get("type") == "directory":
            continue
        rel = _strip_dot_slash(str(entry.get("path") or ""))
        if not rel or _matches_any(rel, excluded_files):
            continue
        scanned += 1
        is_third_party = _matches_any(rel, third_party_paths)

        expr = _extract_scancode_expr(entry)
        if expr:
            ok, _, detail = check_expression(expr, rel, policy)
            if not ok:
                violations.append(f"ScanCode license violation in {rel}: {expr!r} ({detail})")

        if not is_third_party:
            for c_entry in entry.get("copyrights", []) or []:
                c_text = str(c_entry.get("copyright") or c_entry.get("value") or "")
                if not c_text:
                    continue
                if not any(holder.lower() in c_text.lower() for holder in first_party_holders):
                    violations.append(
                        f"ScanCode unexpected third-party copyright in {rel}: {c_text[:100]}"
                    )

    return scanned, violations


# =============================================================================
# CycloneDX 1.5 SBOM Generator
# =============================================================================


def build_cyclonedx_sbom(
    policy: dict[str, Any],
    records: list[ComponentRecord],
    triplets: list[str],
) -> dict[str, Any]:
    project = policy.get("project", {})
    proj_name = project.get("name", "octarine-engine")
    proj_license = project.get("license", "MIT")
    timestamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    components: list[dict[str, Any]] = []
    for rec in records:
        if rec.origin == "overlay":
            continue
        scope_map = {
            "shipped": "required",
            "dev": "optional",
            "tool": "excluded",
            "docs": "excluded",
        }
        purl_name = urllib.parse.quote(rec.name, safe="")
        purl_version = urllib.parse.quote(rec.version, safe="")
        comp: dict[str, Any] = {
            "type": "library",
            "name": rec.name,
            "version": rec.version,
            "scope": scope_map.get(rec.scope, "required"),
            "purl": f"pkg:generic/{purl_name}@{purl_version}",
            "licenses": [{"expression": rec.license_expr}],
            "properties": [
                {"name": "octarine:origin", "value": rec.origin},
                {"name": "octarine:scope", "value": rec.scope},
                {"name": "octarine:elected_licenses", "value": ", ".join(rec.elected_licenses)},
            ],
        }
        if rec.triplet:
            comp["properties"].append({"name": "octarine:vcpkg_triplet", "value": rec.triplet})
        if rec.path and rec.origin == "vendored":
            comp["properties"].append({"name": "octarine:repo_path", "value": rec.path})
        components.append(comp)

    return {
        "bomFormat": "CycloneDX",
        "specVersion": "1.5",
        "serialNumber": f"urn:uuid:{uuid.uuid4()}",
        "version": 1,
        "metadata": {
            "timestamp": timestamp,
            "tools": {
                "components": [
                    {
                        "type": "application",
                        "name": "octarine-check-licenses",
                        "version": "1.1.0",
                    }
                ]
            },
            "component": {
                "type": "library",
                "name": proj_name,
                "licenses": [{"expression": proj_license}],
                "properties": [
                    {"name": "octarine:triplets", "value": ", ".join(triplets) or "static-only"},
                ],
            },
        },
        "components": components,
    }


# =============================================================================
# CLI & Reporting
# =============================================================================


def _resolve_vcpkg_dir(args: argparse.Namespace, repo_root: Path) -> Path | None:
    if args.static_only:
        return None
    if args.vcpkg_dir:
        return Path(args.vcpkg_dir).resolve()
    if args.build_dir:
        return (Path(args.build_dir) / "vcpkg_installed").resolve()
    default_dir = repo_root / "build" / "player-debug" / "vcpkg_installed"
    return default_dir if default_dir.is_dir() else None


def _print_table(
    records: list[ComponentRecord],
    violations: list[str],
    triplets: list[str],
    source_count: int,
    scancode_count: int,
) -> None:
    header = f"{'ORIGIN':9} {'SCOPE':8} {'COMPONENT':26} {'VERSION':12} {'STATUS':6} {'LICENSE'}"
    print(header)
    print("-" * len(header) + "-" * 24)
    for rec in records:
        status = "PASS" if rec.ok else "FAIL"
        suffix = f" ({rec.detail})" if (not rec.ok or "elected " in rec.detail) else ""
        print(
            f"{rec.origin:9} {rec.scope:8} {rec.name:26} {rec.version:12} {status:6} "
            f"{rec.license_expr}{suffix}"
        )
    print()
    triplet_info = ", ".join(triplets) if triplets else "none (static-only)"
    extras: list[str] = [f"vcpkg triplets: {triplet_info}"]
    if source_count:
        extras.append(f"source files: {source_count}")
    if scancode_count:
        extras.append(f"scancode files: {scancode_count}")
    print(f"Scanned {len(records)} component entries ({', '.join(extras)}).")
    if violations:
        print(f"\nFAIL: {len(violations)} license compliance violation(s):")
        for v in violations:
            print(f"  - {v}")
    else:
        print("PASS: All license and copyright compliance checks passed.")


def _build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Check open-source license compliance and optionally generate a CycloneDX SBOM."
    )
    parser.add_argument(
        "--policy",
        default=str(DEFAULT_POLICY_PATH),
        help="Path to license-policy.json (default: repo root)",
    )
    parser.add_argument(
        "--repo-root",
        default=str(REPO_ROOT),
        help="Repository root directory (default: parent of scripts/)",
    )
    parser.add_argument(
        "--build-dir",
        help="CMake build directory containing vcpkg_installed/",
    )
    parser.add_argument(
        "--vcpkg-dir",
        help="Explicit path to vcpkg_installed/ directory",
    )
    parser.add_argument(
        "--triplet",
        help="Restrict vcpkg scan to a single triplet (e.g. arm64-osx, x64-linux)",
    )
    parser.add_argument(
        "--static-only",
        action="store_true",
        help="Run only repo-static checks (root LICENSE, REUSE.toml, overlays, vendored libs)",
    )
    parser.add_argument(
        "--require-vcpkg",
        action="store_true",
        help="Fail if vcpkg_installed is missing or contains no scanned ports",
    )
    parser.add_argument(
        "--scan-source",
        action="store_true",
        help="Scan tracked source/script/shader files for SPDX tags, copyleft prose, and third-party copyrights",
    )
    parser.add_argument(
        "--files",
        nargs="*",
        help="Explicit repo-relative files to scan (implies --scan-source)",
    )
    parser.add_argument(
        "--scancode",
        help="Path to ScanCode Toolkit JSON report to validate against policy",
    )
    parser.add_argument(
        "--sbom",
        help="Write a CycloneDX 1.5 JSON SBOM to this path",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Output machine-readable JSON report instead of a table",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    args = _build_arg_parser().parse_args(argv)

    repo_root = Path(args.repo_root).resolve()
    try:
        policy = load_policy(Path(args.policy).resolve())
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    all_records: list[ComponentRecord] = []
    all_violations: list[str] = []
    triplets_scanned: list[str] = []
    source_count = 0
    scancode_count = 0

    all_violations.extend(check_root_license(repo_root, policy))
    all_violations.extend(check_reuse_toml(repo_root, policy))

    overlay_recs, overlay_viols, overlay_licenses = check_overlay_ports(repo_root, policy)
    all_records.extend(overlay_recs)
    all_violations.extend(overlay_viols)

    vendored_recs, vendored_viols = check_vendored_packages(repo_root, policy)
    all_records.extend(vendored_recs)
    all_violations.extend(vendored_viols)

    vcpkg_dir = _resolve_vcpkg_dir(args, repo_root)
    if vcpkg_dir is not None and vcpkg_dir.is_dir():
        vcpkg_recs, vcpkg_viols, triplets_scanned = check_vcpkg_ports(
            vcpkg_dir,
            repo_root,
            policy,
            triplet_filter=args.triplet,
            overlay_licenses=overlay_licenses,
        )
        all_records.extend(vcpkg_recs)
        all_violations.extend(vcpkg_viols)
        if args.require_vcpkg and not vcpkg_recs:
            all_violations.append(
                f"No vcpkg ports found under {vcpkg_dir} (--require-vcpkg was set)"
            )
    elif args.require_vcpkg and not args.static_only:
        all_violations.append(
            f"vcpkg_installed directory not found ({vcpkg_dir or 'none specified'}); "
            "pass --build-dir or --vcpkg-dir after CMake configure"
        )

    if args.scan_source or args.files is not None:
        source_count, source_viols = scan_source_files(
            repo_root, policy, explicit_files=args.files
        )
        all_violations.extend(source_viols)

    if args.scancode:
        try:
            scancode_count, scancode_viols = check_scancode_report(
                Path(args.scancode).resolve(), policy
            )
            all_violations.extend(scancode_viols)
        except (OSError, ValueError, json.JSONDecodeError) as exc:
            print(f"error: {exc}", file=sys.stderr)
            return 2

    if args.sbom and not all_violations:
        sbom_path = Path(args.sbom)
        sbom_path.parent.mkdir(parents=True, exist_ok=True)
        sbom = build_cyclonedx_sbom(policy, all_records, triplets_scanned)
        sbom_path.write_text(json.dumps(sbom, indent=2) + "\n", encoding="utf-8")

    if args.json:
        payload = {
            "ok": len(all_violations) == 0,
            "triplets": triplets_scanned,
            "source_files_scanned": source_count,
            "scancode_files_scanned": scancode_count,
            "violations": all_violations,
            "components": [dataclasses.asdict(r) for r in all_records],
        }
        print(json.dumps(payload, indent=2))
    else:
        _print_table(all_records, all_violations, triplets_scanned, source_count, scancode_count)

    return 0 if not all_violations else 1


if __name__ == "__main__":
    sys.exit(main())
