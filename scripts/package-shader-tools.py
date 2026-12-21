#!/usr/bin/env python3
"""Stage, verify, and archive a self-contained Octarine Engine shader toolchain bundle.

Bundles:
  bin/  octarine-shaderc, slangc, slangd (optional), shadercross, glslc, spirv-val
  lib/  runtime shared libraries (excluding unused libslang-llvm)
  THIRD_PARTY_NOTICES/  redistribution licenses
  manifest.json         bundle metadata

Standalone dxc is intentionally omitted because shadercross handles HLSL -> SPIR-V directly.
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import zipfile
from pathlib import Path

REQUIRED_TOOLS = ["slangc", "shadercross", "glslc", "spirv-val"]
OPTIONAL_TOOLS = ["slangd"]
EXCLUDED_LIB_PREFIXES = ("libslang-llvm", "slang-llvm", "libgfx", "gfx.")


def detect_platform() -> str:
    sys_name = platform.system().lower()
    if sys_name == "darwin":
        return "macos"
    if sys_name == "windows":
        return "windows"
    return "linux"


def exe_name(name: str, plat: str) -> str:
    return f"{name}.exe" if plat == "windows" and not name.endswith(".exe") else name


def find_executable(name: str, search_dirs: list[Path], plat: str) -> Path | None:
    target = exe_name(name, plat)
    for d in search_dirs:
        cand = d / target
        if cand.is_file():
            return cand
    found = shutil.which(target)
    return Path(found) if found else None


def copy_preserving_symlink(src: Path, dst: Path) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.exists() or dst.is_symlink():
        dst.unlink()
    if src.is_symlink():
        os.symlink(os.readlink(src), dst)
    else:
        shutil.copy2(src, dst)


def should_copy_lib(p: Path, plat: str) -> bool:
    name = p.name
    if any(name.startswith(prefix) for prefix in EXCLUDED_LIB_PREFIXES):
        return False
    if plat == "macos":
        return name.endswith(".dylib")
    if plat == "windows":
        return name.lower().endswith(".dll")
    return ".so" in name and not name.endswith(".a")


def collect_macos_needed_dylibs(resolved_tools: list[Path], staging: Path) -> None:
    """Resolve @rpath and Homebrew dylibs referenced by any staged macOS binary (e.g. brew spirv-val/glslc)."""
    lib_dst = staging / "lib"
    lib_dst.mkdir(parents=True, exist_ok=True)
    bin_dst = staging / "bin"

    extra_lib_dirs: list[Path] = []
    for tp in resolved_tools:
        for p in (tp, tp.resolve()):
            for cand in (p.parent, p.parent.parent / "lib"):
                if cand.is_dir() and cand not in extra_lib_dirs:
                    extra_lib_dirs.append(cand)
    for brew_lib in (Path("/opt/homebrew/lib"), Path("/usr/local/lib")):
        if brew_lib.is_dir() and brew_lib not in extra_lib_dirs:
            extra_lib_dirs.append(brew_lib)

    for bin_file in sorted(bin_dst.iterdir()):
        if not bin_file.is_file():
            continue
        rpath_proc = subprocess.run(["otool", "-l", str(bin_file)], capture_output=True, text=True)
        if "@executable_path/../lib" not in rpath_proc.stdout:
            subprocess.run(
                ["install_name_tool", "-add_rpath", "@executable_path/../lib", str(bin_file)],
                capture_output=True,
            )
            subprocess.run(["codesign", "--force", "--sign", "-", str(bin_file)], capture_output=True)

    queue: list[Path] = [p for p in bin_dst.iterdir() if p.is_file()] + [
        p for p in lib_dst.iterdir() if p.is_file() and not p.is_symlink()
    ]
    seen: set[Path] = set()
    while queue:
        cur = queue.pop()
        if cur in seen:
            continue
        seen.add(cur)
        proc = subprocess.run(["otool", "-L", str(cur)], capture_output=True, text=True)
        if proc.returncode != 0:
            continue
        for line in proc.stdout.splitlines()[1:]:
            dep = line.strip().split(" (", 1)[0]
            if not dep or dep.startswith("/usr/lib/") or dep.startswith("/System/"):
                continue
            dep_name = Path(dep).name
            if any(dep_name.startswith(prefix) for prefix in EXCLUDED_LIB_PREFIXES):
                continue
            dst = lib_dst / dep_name
            if not dst.exists() and not dst.is_symlink():
                src_cand: Path | None = None
                if dep.startswith("/") and Path(dep).exists():
                    src_cand = Path(dep)
                else:
                    for d in extra_lib_dirs:
                        c = d / dep_name
                        if c.exists():
                            src_cand = c
                            break
                if src_cand is not None:
                    shutil.copy2(src_cand.resolve(), dst)
                    queue.append(dst)
            if dep.startswith("/opt/homebrew/") or dep.startswith("/usr/local/"):
                subprocess.run(
                    ["install_name_tool", "-change", dep, f"@rpath/{dep_name}", str(cur)],
                    capture_output=True,
                )
                subprocess.run(
                    ["install_name_tool", "-add_rpath", "@executable_path/../lib", str(cur)],
                    capture_output=True,
                )
                subprocess.run(["codesign", "--force", "--sign", "-", str(cur)], capture_output=True)


def collect_runtime_libs(tool_paths: list[Path], plat: str, staging: Path) -> None:
    lib_dst = staging / ("bin" if plat == "windows" else "lib")
    lib_dst.mkdir(parents=True, exist_ok=True)

    candidate_dirs: list[Path] = []
    for tp in tool_paths:
        bin_dir = tp.parent
        for d in (bin_dir, bin_dir.parent / "lib"):
            if d.is_dir() and d not in candidate_dirs:
                candidate_dirs.append(d)

    for d in candidate_dirs:
        for entry in sorted(d.iterdir()):
            if entry.is_dir() and entry.name.startswith("slang-standard-module"):
                dst_dir = staging / "lib" / entry.name
                if not dst_dir.exists():
                    shutil.copytree(entry, dst_dir, symlinks=True)
                continue
            if (entry.is_file() or entry.is_symlink()) and should_copy_lib(entry, plat):
                dst = lib_dst / entry.name
                if not dst.exists() and not dst.is_symlink():
                    copy_preserving_symlink(entry, dst)


def _copy_upstream_notices(notice_dirs: list[Path], upstream_dst: Path) -> list[str]:
    """Copy LICENSE/NOTICE/COPYRIGHT files from staged tool directories."""
    copied: list[str] = []
    seen_names: set[str] = set()
    for base in notice_dirs:
        if not base.is_dir():
            continue
        for root, dirs, files in os.walk(base):
            rel_root = Path(root).relative_to(base)
            if len(rel_root.parts) > 3:
                dirs[:] = []
                continue
            dirs[:] = sorted(d for d in dirs if not d.startswith("."))
            for fname in sorted(files):
                upper = fname.upper()
                if not any(tok in upper for tok in ("LICENSE", "COPYING", "NOTICE", "COPYRIGHT")):
                    continue
                src = Path(root) / fname
                if src.suffix.lower() in (".h", ".hpp", ".c", ".cpp", ".slang", ".spv", ".exe", ".dll", ".so", ".dylib", ".a", ".lib"):
                    continue
                prefix = base.name.lstrip("_") or base.name
                rel_name = "_".join(rel_root.parts + (fname,)) if rel_root.parts else fname
                out_name = f"{prefix}-{rel_name}" if not rel_name.lower().startswith(prefix.lower()) else rel_name
                if out_name in seen_names:
                    continue
                seen_names.add(out_name)
                upstream_dst.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src, upstream_dst / out_name)
                copied.append(out_name)
    return copied


def write_notices(repo_root: Path, staging: Path, notice_dirs: list[Path] | None = None) -> None:
    notices_dir = staging / "THIRD_PARTY_NOTICES"
    notices_dir.mkdir(parents=True, exist_ok=True)

    canonical_copies = [
        (repo_root / "LICENSE", "OctarineEngine-LICENSE.txt"),
        (repo_root / "LICENSES" / "Apache-2.0.txt", "Apache-2.0.txt"),
        (repo_root / "LICENSES" / "MIT.txt", "MIT.txt"),
        (repo_root / "LICENSES" / "Zlib.txt", "Zlib.txt"),
        (
            repo_root / "tools" / "octarine-shaderc" / "third_party" / "spirv-reflect" / "LICENSE",
            "spirv-reflect-LICENSE.txt",
        ),
    ]
    for src, dst_name in canonical_copies:
        if src.is_file():
            shutil.copy2(src, notices_dir / dst_name)

    upstream_files = _copy_upstream_notices(notice_dirs or [], notices_dir / "upstream")
    upstream_note = (
        "\nUpstream component notices included in THIRD_PARTY_NOTICES/upstream/:\n"
        + "\n".join(f"  - {name}" for name in upstream_files)
        + "\n"
        if upstream_files
        else ""
    )

    summary = f"""Octarine Engine Shader Toolchain Bundle - Third-Party Notices

This developer-only offline toolchain archive bundles the following third-party components
(none of these libraries are linked into shipping Octarine Engine runtime binaries):

- Octarine Engine (octarine-shaderc): MIT (see OctarineEngine-LICENSE.txt)
- nlohmann/json (compiled into octarine-shaderc): MIT (see MIT.txt)
- Slang (slangc, slangd, libslang): Apache-2.0 WITH LLVM-exception (https://github.com/shader-slang/slang)
- SDL3 (libSDL3 runtime): Zlib (see Zlib.txt)
- SDL_shadercross (shadercross, libSDL3_shadercross, SPIRV-Cross, DXC): Zlib / Apache-2.0 / NCSA (https://github.com/libsdl-org/SDL_shadercross)
- SPIRV-Reflect (inside octarine-shaderc): Apache-2.0 AND MIT (see spirv-reflect-LICENSE.txt, MIT.txt)
- shaderc (glslc): Apache-2.0 (see Apache-2.0.txt; https://github.com/google/shaderc)
- SPIRV-Tools (spirv-val): Apache-2.0 (see Apache-2.0.txt; https://github.com/KhronosGroup/SPIRV-Tools)
{upstream_note}"""
    (notices_dir / "THIRD_PARTY_NOTICES.txt").write_text(summary, encoding="utf-8")


def pack_archive(staging: Path, out_path: Path) -> None:
    out_path.parent.mkdir(parents=True, exist_ok=True)
    if out_path.name.endswith(".zip"):
        with zipfile.ZipFile(out_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            for root, _, files in os.walk(staging):
                for f in sorted(files):
                    full = Path(root) / f
                    zf.write(full, full.relative_to(staging).as_posix())
    else:
        with tarfile.open(out_path, "w:gz") as tf:
            for item in sorted(staging.iterdir()):
                tf.add(item, arcname=item.name)


def verify_archive(out_path: Path, repo_root: Path, plat: str) -> None:
    with tempfile.TemporaryDirectory(prefix="oct_shader_bundle_verify_") as tmp:
        tmp_path = Path(tmp)
        extract_dir = tmp_path / "extracted"
        out_dir = tmp_path / "compiled"
        extract_dir.mkdir()
        out_dir.mkdir()

        if out_path.name.endswith(".zip"):
            with zipfile.ZipFile(out_path, "r") as zf:
                zf.extractall(extract_dir)
        else:
            with tarfile.open(out_path, "r:gz") as tf:
                tf.extractall(extract_dir)

        shaderc = extract_dir / "bin" / exe_name("octarine-shaderc", plat)
        if not shaderc.is_file():
            raise RuntimeError(f"Extracted archive missing {shaderc}")

        notices_dir = extract_dir / "THIRD_PARTY_NOTICES"
        for req_notice in (
            "THIRD_PARTY_NOTICES.txt",
            "OctarineEngine-LICENSE.txt",
            "Apache-2.0.txt",
            "MIT.txt",
            "Zlib.txt",
            "spirv-reflect-LICENSE.txt",
        ):
            notice_path = notices_dir / req_notice
            if not notice_path.is_file() or notice_path.stat().st_size == 0:
                raise RuntimeError(f"Extracted archive missing or empty notice file: {notice_path}")

        # Run with stripped PATH and without OCTARINE_SHADER_TOOLS_DIR / VULKAN_SDK
        # to prove the extracted bundle is 100% self-contained and relocatable.
        clean_env = {k: v for k, v in os.environ.items()
                     if k not in ("OCTARINE_SHADER_TOOLS_DIR", "OCTARINE_SHADERC", "VULKAN_SDK")}
        clean_env["PATH"] = "/usr/bin:/bin" if plat != "windows" else os.environ.get("SystemRoot", r"C:\Windows") + r"\System32"

        shaders_lib = repo_root / "shaders" / "lib"
        checks = [
            (repo_root / "shaders" / "palette_flash.slang", "palette_flash_slang"),
            (repo_root / "shaders" / "pixel_outline.slang", "pixel_outline_slang"),
            (repo_root / "shaders" / "palette_flash.frag.glsl", "palette_flash_glsl"),
        ]
        reflections: dict[str, dict] = {}
        for src, name in checks:
            cmd = [
                str(shaderc),
                "--name", name,
                "--out-dir", str(out_dir),
                "--targets", "spv,msl,dxil",
                "-I", str(shaders_lib),
                str(src),
            ]
            proc = subprocess.run(cmd, env=clean_env, capture_output=True, text=True)
            if proc.returncode != 0:
                raise RuntimeError(f"Bundle smoke test failed for {src.name}:\n{proc.stderr}\n{proc.stdout}")
            for ext in (".frag.spv", ".frag.msl", ".frag.dxil", ".shader.json"):
                artifact = out_dir / f"{name}{ext}"
                if not artifact.is_file() or artifact.stat().st_size == 0:
                    raise RuntimeError(f"Missing or empty smoke output: {artifact}")
            reflections[name] = json.loads((out_dir / f"{name}.shader.json").read_text(encoding="utf-8"))

        # Verify Slang vs GLSL reflection parity on palette_flash.
        sl = reflections["palette_flash_slang"]
        gl = reflections["palette_flash_glsl"]
        if sl["resources"] != gl["resources"] or sl["uniform_buffers"][0]["fields"] != gl["uniform_buffers"][0]["fields"]:
            raise RuntimeError(f"Reflection parity mismatch between Slang and GLSL palette_flash!\nSlang: {sl}\nGLSL: {gl}")

        # Verify bundled share/octarine/shaders/lib auto-discovery + HLSL multi-include compilation.
        hlsl_src = tmp_path / "smoke_tint.hlsl"
        hlsl_src.write_text(
            '#include "octarine_sdl3.hlsl"\n'
            'cbuffer SmokeBlock : register(b0, space3) { float4 u_tint; };\n'
            'float4 main(FragmentInput input) : SV_Target0 {\n'
            '    float4 texel = oct_sample_sprite(input.uv) * input.color;\n'
            '    return float4(lerp(texel.rgb, u_tint.rgb, saturate(u_tint.a)), texel.a);\n'
            '}\n',
            encoding="utf-8",
        )
        extra_inc = tmp_path / "extra_inc"
        extra_inc.mkdir()
        hlsl_dep = tmp_path / "smoke_tint.d"
        hlsl_cmd = [
            str(shaderc),
            "--name", "smoke_tint_hlsl",
            "--out-dir", str(out_dir),
            "--targets", "spv,msl,dxil",
            "--depfile", str(hlsl_dep),
            "-I", str(extra_inc),
            str(hlsl_src),
        ]
        hlsl_proc = subprocess.run(hlsl_cmd, env=clean_env, capture_output=True, text=True)
        if hlsl_proc.returncode != 0:
            raise RuntimeError(f"Bundle HLSL smoke test failed:\n{hlsl_proc.stderr}\n{hlsl_proc.stdout}")
        if not hlsl_dep.is_file() or hlsl_dep.stat().st_size == 0:
            raise RuntimeError(f"Bundle HLSL smoke test did not emit depfile: {hlsl_dep}")
        for ext in (".frag.spv", ".frag.msl", ".frag.dxil", ".shader.json"):
            artifact = out_dir / f"smoke_tint_hlsl{ext}"
            if not artifact.is_file() or artifact.stat().st_size == 0:
                raise RuntimeError(f"Missing or empty HLSL smoke output: {artifact}")
        print("[package-shader-tools] Smoke test, Slang/GLSL parity & HLSL auto-include PASSED.")


def main() -> int:
    parser = argparse.ArgumentParser(description="Package Octarine Engine shader toolchain bundle.")
    parser.add_argument("--shaderc", required=True, help="Path to built octarine-shaderc executable")
    parser.add_argument("--tool-dir", action="append", default=[], help="Directory containing shader CLI tools (repeatable)")
    parser.add_argument("--vulkan-bin", default="", help="Optional Vulkan SDK bin directory")
    parser.add_argument("--out", required=True, help="Output archive path (.tar.gz or .zip)")
    parser.add_argument("--version", default="dev", help="Release version string")
    parser.add_argument("--platform", default="", help="Platform tag (linux, macos, windows)")
    parser.add_argument("--repo-root", default=str(Path(__file__).resolve().parent.parent))
    parser.add_argument(
        "--notice-dir",
        action="append",
        default=[],
        help="Optional directory to collect upstream LICENSE/NOTICE files from (repeatable)",
    )
    parser.add_argument("--verify", action="store_true", help="Extract and smoke-test the produced archive")
    args = parser.parse_args()

    plat = args.platform or detect_platform()
    repo_root = Path(args.repo_root).resolve()
    shaderc_src = Path(args.shaderc).resolve()
    if not shaderc_src.is_file():
        print(f"error: octarine-shaderc not found at {shaderc_src}", file=sys.stderr)
        return 1

    search_dirs = [Path(d).resolve() for d in args.tool_dir if d]
    if args.vulkan_bin:
        search_dirs.append(Path(args.vulkan_bin).resolve())
    if os.environ.get("VULKAN_SDK"):
        search_dirs.append(Path(os.environ["VULKAN_SDK"]) / "bin")

    resolved: dict[str, Path] = {"octarine-shaderc": shaderc_src}
    missing: list[str] = []
    for name in REQUIRED_TOOLS:
        found = find_executable(name, search_dirs, plat)
        if found is None:
            missing.append(name)
        else:
            resolved[name] = found
    for name in OPTIONAL_TOOLS:
        found = find_executable(name, search_dirs, plat)
        if found is not None:
            resolved[name] = found

    if missing:
        print(f"error: missing required shader tools: {', '.join(missing)}", file=sys.stderr)
        return 1

    with tempfile.TemporaryDirectory(prefix="oct_shader_stage_") as tmp:
        staging = Path(tmp) / "stage"
        bin_dir = staging / "bin"
        bin_dir.mkdir(parents=True)

        for name, src in resolved.items():
            dst = bin_dir / exe_name(name, plat)
            shutil.copy2(src, dst)
            if plat != "windows":
                dst.chmod(dst.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
            # Copy companion .slang stdlib files beside slangc if present.
            if name == "slangc":
                for slang_aux in src.parent.glob("*.slang"):
                    shutil.copy2(slang_aux, bin_dir / slang_aux.name)

        collect_runtime_libs(
            [p for k, p in resolved.items() if k in ("slangc", "slangd", "shadercross")],
            plat,
            staging,
        )
        if plat == "macos":
            collect_macos_needed_dylibs(list(resolved.values()), staging)
        shaders_lib_src = repo_root / "shaders" / "lib"
        if shaders_lib_src.is_dir():
            shutil.copytree(shaders_lib_src, staging / "share" / "octarine" / "shaders" / "lib")
        notice_dirs = [Path(d).resolve() for d in args.notice_dir if d]
        write_notices(repo_root, staging, notice_dirs=notice_dirs)

        manifest = {
            "schema_version": 1,
            "version": args.version,
            "platform": plat,
            "arch": platform.machine(),
            "tools": sorted(resolved.keys()),
        }
        (staging / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

        out_path = Path(args.out).resolve()
        pack_archive(staging, out_path)
        size_mb = out_path.stat().st_size / (1024 * 1024)
        print(f"[package-shader-tools] Wrote {out_path} ({size_mb:.1f} MB)")

    if args.verify:
        verify_archive(Path(args.out).resolve(), repo_root, plat)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
