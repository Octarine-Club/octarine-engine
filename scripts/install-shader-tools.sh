#!/usr/bin/env bash
# Install or verify the Octarine Engine offline shader toolchain bundle.
# Default: downloads the single prebuilt OctarineEngine-<version>-shader-tools-<platform>.tar.gz
# archive from GitHub Releases into ~/.cache/octarine/shader-tools (auto-discovered by CMake,
# octarine-shaderc, and ShaderHotReload with zero shell config required).
set -euo pipefail

REPO="${OCTARINE_ENGINE_REPO:-Octarine-Club/octarine-engine}"
VERSION="${OCTARINE_SHADER_TOOLS_VERSION:-latest}"
DEST_DIR="${OCTARINE_SHADER_TOOLS_DIR:-${HOME}/.cache/octarine/shader-tools}"
SLANG_VERSION="${OCTARINE_SLANG_VERSION:-2025.24.2}"
CHECK_ONLY=0
FROM_UPSTREAM=0

for arg in "$@"; do
  case "$arg" in
    --check) CHECK_ONLY=1 ;;
    --from-upstream) FROM_UPSTREAM=1 ;;
    --dest=*) DEST_DIR="${arg#*=}" ;;
    --version=*) VERSION="${arg#*=}" ;;
    --repo=*) REPO="${arg#*=}" ;;
    --help|-h)
      echo "Usage: $0 [--check] [--version=latest|vX.Y.Z] [--repo=owner/name] [--dest=<dir>] [--from-upstream]"
      echo "Installs octarine-shaderc, slangc, shadercross, glslc, and spirv-val into ~/.cache/octarine/shader-tools."
      exit 0
      ;;
  esac
done

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

find_tool() {
  local name="$1"
  for d in "$DEST_DIR/bin" "$DEST_DIR" "${REPO_ROOT}/build/tools/octarine-shaderc/bin" "${VULKAN_SDK:-}/bin"; do
    if [[ -n "$d" && -x "$d/$name" ]]; then
      echo "$d/$name"
      return 0
    fi
  done
  command -v "$name" 2>/dev/null || true
}

check_tools() {
  local missing=0
  for tool in octarine-shaderc slangc shadercross glslc spirv-val; do
    local found
    found="$(find_tool "$tool")"
    if [[ -n "$found" ]]; then
      printf "  [ok]      %-18s -> %s\n" "$tool" "$found"
    else
      printf "  [missing] %-18s\n" "$tool"
      missing=1
    fi
  done
  for opt in slangd dxc; do
    local found
    found="$(find_tool "$opt")"
    if [[ -n "$found" ]]; then
      printf "  [ok]      %-18s -> %s (optional)\n" "$opt" "$found"
    fi
  done
  return "$missing"
}

if [[ "$CHECK_ONLY" -eq 1 ]]; then
  if check_tools; then
    echo "All required shader toolchain CLIs are available."
    exit 0
  fi
  echo ""
  echo "Run '$0' to download the prebuilt shader-tools bundle into ${DEST_DIR},"
  echo "or pass --from-upstream to fetch Slang and install Vulkan SDK / SDL_shadercross manually."
  exit 1
fi

OS="$(uname -s)"
ARCH="$(uname -m)"
mkdir -p "$DEST_DIR"

if [[ "$FROM_UPSTREAM" -eq 0 ]]; then
  PLAT=""
  case "$OS" in
    Darwin) PLAT="macos" ;;
    Linux)  PLAT="linux" ;;
    *) echo "Unsupported OS for prebuilt tarball: $OS (use install-shader-tools.ps1 on Windows)"; exit 1 ;;
  esac

  TMP_DIR="$(mktemp -d)"
  trap 'rm -rf "$TMP_DIR"' EXIT
  PATTERN="OctarineEngine-*-shader-tools-${PLAT}.tar.gz"
  ARCHIVE=""

  if command -v gh >/dev/null 2>&1; then
    if [[ "$VERSION" == "latest" ]]; then
      gh release download --repo "$REPO" --pattern "$PATTERN" --dir "$TMP_DIR" 2>/dev/null || true
    else
      TAG="$VERSION"; [[ "$TAG" == v* ]] || TAG="v${TAG}"
      gh release download "$TAG" --repo "$REPO" --pattern "$PATTERN" --dir "$TMP_DIR" 2>/dev/null || true
    fi
    ARCHIVE="$(find "$TMP_DIR" -maxdepth 1 -type f -name "$PATTERN" | head -n 1)"
  fi

  if [[ -z "$ARCHIVE" ]]; then
    API_URL="https://api.github.com/repos/${REPO}/releases/latest"
    if [[ "$VERSION" != "latest" ]]; then
      TAG="$VERSION"; [[ "$TAG" == v* ]] || TAG="v${TAG}"
      API_URL="https://api.github.com/repos/${REPO}/releases/tags/${TAG}"
    fi
    ASSET_URL="$(curl -sfL "$API_URL" | python3 -c "import json,sys; d=json.load(sys.stdin); print(next((a['browser_download_url'] for a in d.get('assets',[]) if a['name'].endswith('-shader-tools-${PLAT}.tar.gz')), ''))" 2>/dev/null || true)"
    if [[ -n "$ASSET_URL" ]]; then
      ARCHIVE="${TMP_DIR}/shader-tools.tar.gz"
      echo "Downloading ${ASSET_URL} ..."
      curl -fL "$ASSET_URL" -o "$ARCHIVE"
    fi
  fi

  if [[ -n "$ARCHIVE" && -f "$ARCHIVE" ]]; then
    tar -xzf "$ARCHIVE" -C "$DEST_DIR"
    if [[ "$OS" == "Darwin" ]]; then
      xattr -dr com.apple.quarantine "$DEST_DIR" 2>/dev/null || true
    fi
    echo "Installed shader toolchain bundle into ${DEST_DIR} (auto-discovered by CMake and ShaderHotReload)."
    check_tools
    exit 0
  fi

  echo "No published shader-tools release asset found for ${REPO} (${VERSION}, ${PLAT})."
  echo "Re-run with --from-upstream to fetch Slang directly, or publish a release via .github/workflows/package.yml."
  exit 1
fi

if [[ -z "$(find_tool slangc)" ]]; then
  SLANG_TAG=""
  case "${OS}-${ARCH}" in
    Darwin-arm64)  SLANG_TAG="macos-aarch64" ;;
    Darwin-x86_64) SLANG_TAG="macos-x86_64" ;;
    Linux-x86_64)  SLANG_TAG="linux-x86_64" ;;
    Linux-aarch64) SLANG_TAG="linux-aarch64" ;;
  esac
  if [[ -n "$SLANG_TAG" ]]; then
    URL="https://github.com/shader-slang/slang/releases/download/v${SLANG_VERSION}/slang-${SLANG_VERSION}-${SLANG_TAG}.tar.gz"
    echo "Fetching Slang ${SLANG_VERSION} (${SLANG_TAG}) -> ${DEST_DIR} ..."
    curl -fL "$URL" | tar -xz -C "$DEST_DIR"
  fi
fi

check_tools || true
