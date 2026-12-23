#!/usr/bin/env bash
# Ephemeral Tart macOS arm64 self-hosted GitHub Actions runner manager.
#
# Runs each GitHub Actions job inside a fresh APFS copy-on-write clone of a
# golden Tart macOS VM, registers it as a single-use (--ephemeral) runner, and
# deletes the VM immediately when the job finishes or on Ctrl+C.
#
# SECURITY WARNING:
#   Never point a self-hosted runner at pull_request workflows on a PUBLIC repo.
#   Restrict public repos strictly to tag/release or manual workflow_dispatch
#   workflows (for example package.yml via repository variable OCTARINE_MACOS_RUNNER).
#
# Usage:
#   # 1. Provision (or re-provision) the golden base VM:
#   ./scripts/tart-runner.sh --provision
#
#   # 2. Run ephemeral runners for a repository (loops until Ctrl+C):
#   ./scripts/tart-runner.sh --repo Octarine-Club/octarine-engine
#   ./scripts/tart-runner.sh --repo mblackman/gravewarden --once
#
#   # Run up to 2 parallel instances in separate terminals (Apple macOS VM EULA limit: 2).

set -euo pipefail

MODE="run"
REPO=""
BASE_VM="octarine-runner-base"
IMAGE="ghcr.io/cirruslabs/macos-sequoia-xcode:latest"
LABEL="tart-macos"
NAME_PREFIX="tart-macos-$(hostname -s)"
CPU=8
MEMORY=16384
ONCE=0
DRY_RUN=0
USE_SOFTNET=0
GH_USER=""
TOKEN_ENV="GITHUB_RUNNER_TOKEN"
CACHE_DIR=""
BOOT_TIMEOUT=120
RUNNER_DIR="/Users/admin/actions-runner"

ACTIVE_VM=""
ACTIVE_VM_PID=""
ACTIVE_EXEC_PID=""
PROVISION_VM_PID=""
STOP_REQUESTED=0

usage() {
  cat <<'EOF'
Usage:
  tart-runner.sh --provision [options]
  tart-runner.sh --repo <owner/repo> [options]

Modes:
  --provision                 Pull (if missing) and provision the golden base VM
  --repo <owner/repo>         Run ephemeral self-hosted runner(s) for <owner/repo>

Options:
  --base-vm <name>            Golden base VM name (default: octarine-runner-base)
  --image <oci-ref>           OCI image for --provision when base VM does not exist
                              (default: ghcr.io/cirruslabs/macos-sequoia-xcode:latest)
  --label <labels>            Comma-separated runner labels (default: tart-macos)
  --name-prefix <prefix>      Runner name prefix (default: tart-macos-<hostname>)
  --cpu <n>                   vCPU count per VM (default: 8)
  --memory <MB>               RAM in MB per VM (default: 16384)
  --once                      Run a single job then exit (default: loop until Ctrl+C)
  --gh-user <user>            Specific `gh` account to mint registration tokens
  --token-env <VAR>           Env var holding a manual registration token
                              (default: GITHUB_RUNNER_TOKEN; overrides `gh api`)
  --softnet                   Pass --net-softnet to `tart run` (blocks LAN access;
                              requires softnet privilege setup)
  --cache-dir <host-dir>      Mount a host cache dir into the VM at
                              "/Volumes/My Shared Files/runner-cache"
  --boot-timeout <sec>        Seconds to wait for guest agent readiness (default: 120)
  --dry-run                   Validate host setup, base VM, and token access only
  -h, --help                  Show this help
EOF
}

log() {
  printf '[tart-runner %s] %s\n' "$(date +%H:%M:%S)" "$*" >&2
}

die() {
  log "ERROR: $*"
  exit 1
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --provision) MODE="provision"; shift ;;
    --repo) REPO="${2:?missing value for --repo}"; shift 2 ;;
    --base-vm) BASE_VM="${2:?missing value for --base-vm}"; shift 2 ;;
    --image) IMAGE="${2:?missing value for --image}"; shift 2 ;;
    --label) LABEL="${2:?missing value for --label}"; shift 2 ;;
    --name-prefix) NAME_PREFIX="${2:?missing value for --name-prefix}"; shift 2 ;;
    --cpu) CPU="${2:?missing value for --cpu}"; shift 2 ;;
    --memory) MEMORY="${2:?missing value for --memory}"; shift 2 ;;
    --once) ONCE=1; shift ;;
    --dry-run) DRY_RUN=1; shift ;;
    --softnet) USE_SOFTNET=1; shift ;;
    --gh-user) GH_USER="${2:?missing value for --gh-user}"; shift 2 ;;
    --token-env) TOKEN_ENV="${2:?missing value for --token-env}"; shift 2 ;;
    --cache-dir) CACHE_DIR="${2:?missing value for --cache-dir}"; shift 2 ;;
    --boot-timeout) BOOT_TIMEOUT="${2:?missing value for --boot-timeout}"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) die "Unknown option: $1 (run with --help)" ;;
  esac
done

command -v tart >/dev/null 2>&1 || die "tart is not installed (brew tap openai/tools && brew install openai/tools/tart)"

vm_exists() {
  local target="$1"
  tart list -q 2>/dev/null | grep -Fxq "$target"
}

wait_for_guest() {
  local vm="$1"
  local pid="$2"
  local elapsed=0
  log "Waiting for Tart Guest Agent in ${vm} (timeout ${BOOT_TIMEOUT}s)..."
  while [ "$elapsed" -lt "$BOOT_TIMEOUT" ]; do
    if ! kill -0 "$pid" 2>/dev/null; then
      die "VM process for ${vm} exited unexpectedly during boot."
    fi
    if tart exec "$vm" /usr/bin/true >/dev/null 2>&1; then
      log "Guest agent ready in ${vm} (${elapsed}s)."
      return 0
    fi
    sleep 2
    elapsed=$((elapsed + 2))
  done
  die "Timed out waiting for Tart Guest Agent in ${vm} after ${BOOT_TIMEOUT}s."
}

stop_vm() {
  local vm="$1"
  local pid="$2"
  [ -n "$vm" ] || return 0
  if tart list 2>/dev/null | awk '{print $2, $NF}' | grep -Fq "${vm} running"; then
    log "Stopping VM ${vm}..."
    tart stop "$vm" --timeout 20 >/dev/null 2>&1 || true
  fi
  if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
    for _ in 1 2 3 4 5; do
      kill -0 "$pid" 2>/dev/null || break
      sleep 1
    done
    if kill -0 "$pid" 2>/dev/null; then
      kill -TERM "$pid" 2>/dev/null || true
      sleep 1
      kill -KILL "$pid" 2>/dev/null || true
    fi
    wait "$pid" 2>/dev/null || true
  fi
}

cleanup_ephemeral() {
  local vm="$ACTIVE_VM"
  local pid="$ACTIVE_VM_PID"
  local exec_pid="$ACTIVE_EXEC_PID"
  ACTIVE_VM=""
  ACTIVE_VM_PID=""
  ACTIVE_EXEC_PID=""
  if [ -n "$exec_pid" ] && kill -0 "$exec_pid" 2>/dev/null; then
    kill -TERM "$exec_pid" 2>/dev/null || true
    wait "$exec_pid" 2>/dev/null || true
  fi
  if [ -n "$vm" ]; then
    stop_vm "$vm" "$pid"
    if vm_exists "$vm"; then
      log "Deleting ephemeral VM ${vm}..."
      tart delete "$vm" >/dev/null 2>&1 || true
    fi
  fi
}

on_signal() {
  STOP_REQUESTED=1
  log "Interrupt received; tearing down active VM..."
  cleanup_ephemeral
  exit 130
}

provision_base_vm() {
  if ! vm_exists "$BASE_VM"; then
    log "Cloning ${IMAGE} -> ${BASE_VM}..."
    tart clone "$IMAGE" "$BASE_VM"
  else
    log "Base VM ${BASE_VM} already exists; updating provisioning in place."
  fi

  log "Configuring ${BASE_VM} (${CPU} vCPU, ${MEMORY} MB RAM)..."
  tart set "$BASE_VM" --cpu "$CPU" --memory "$MEMORY"

  PROVISION_VM_PID=""
  trap 'stop_vm "$BASE_VM" "$PROVISION_VM_PID"' EXIT INT TERM

  log "Booting ${BASE_VM} headless for provisioning..."
  tart run --no-graphics --no-audio --no-clipboard --no-usb-accessories "$BASE_VM" >/dev/null 2>&1 &
  PROVISION_VM_PID=$!

  wait_for_guest "$BASE_VM" "$PROVISION_VM_PID"

  log "Installing build dependencies, vcpkg, and GitHub Actions runner in ${BASE_VM}..."
  tart exec -i "$BASE_VM" /bin/sh -c 'cat > /tmp/octarine-provision.sh && chmod +x /tmp/octarine-provision.sh' <<'GUEST_EOF'
#!/usr/bin/env bash
set -euo pipefail
export PATH="/opt/homebrew/opt/python@3.12/libexec/bin:/opt/homebrew/bin:/opt/homebrew/sbin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin"
export HOMEBREW_NO_AUTO_UPDATE=1
export HOMEBREW_NO_INSTALL_CLEANUP=1

echo "==> Guest OS & toolchain:"
sw_vers
uname -m
clang++ --version | sed -n '1p'

if [ -d /Applications/Xcode.app ]; then
  echo "==> Accepting Xcode license (if needed)..."
  sudo xcodebuild -license accept >/dev/null 2>&1 || true
fi

echo "==> Installing Homebrew build tools..."
brew_pkgs=(
  cmake
  ninja
  ccache
  shaderc
  spirv-tools
  git-lfs
  gh
  python@3.12
  autoconf
  automake
  autoconf-archive
  libtool
  pkg-config
  imagemagick
)
missing=()
for pkg in "${brew_pkgs[@]}"; do
  if ! brew list --formula "$pkg" >/dev/null 2>&1; then
    missing+=("$pkg")
  fi
done
if [ "${#missing[@]}" -gt 0 ]; then
  brew install "${missing[@]}" </dev/null
else
  echo "All Homebrew packages already installed."
fi

git lfs install

echo "==> Ensuring vcpkg at $HOME/vcpkg..."
if [ ! -d "$HOME/vcpkg/.git" ]; then
  git clone --depth 1 https://github.com/microsoft/vcpkg.git "$HOME/vcpkg"
else
  git -C "$HOME/vcpkg" pull --ff-only || true
fi
"$HOME/vcpkg/bootstrap-vcpkg.sh" -disableMetrics

echo "==> Installing latest GitHub Actions runner (osx-arm64)..."
mkdir -p "$HOME/actions-runner"
runner_url="$(curl -fsSL https://api.github.com/repos/actions/runner/releases/latest \
  | python3 -c 'import json, sys; d = json.load(sys.stdin); print(next(a["browser_download_url"] for a in d["assets"] if "osx-arm64" in a["name"] and a["name"].endswith(".tar.gz")))')"
runner_ver="$(basename "$runner_url")"
if [ ! -f "$HOME/actions-runner/.installed_archive" ] || [ "$(cat "$HOME/actions-runner/.installed_archive")" != "$runner_ver" ]; then
  rm -rf "$HOME/actions-runner"/*
  curl -fsSL "$runner_url" -o /tmp/actions-runner.tar.gz
  tar -xzf /tmp/actions-runner.tar.gz -C "$HOME/actions-runner"
  rm -f /tmp/actions-runner.tar.gz
  printf '%s\n' "$runner_ver" > "$HOME/actions-runner/.installed_archive"
else
  echo "GitHub Actions runner ${runner_ver} already installed."
fi

cat > "$HOME/actions-runner/.env" <<ENV_EOF
PATH=/opt/homebrew/opt/python@3.12/libexec/bin:/opt/homebrew/bin:/opt/homebrew/sbin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin
VCPKG_ROOT=$HOME/vcpkg
VCPKG_INSTALLATION_ROOT=$HOME/vcpkg
ImageOS=tart-macos15
HOMEBREW_NO_AUTO_UPDATE=1
HOMEBREW_NO_INSTALL_CLEANUP=1
ENV_EOF

grep -Fq '/opt/homebrew/bin' "$HOME/.zprofile" 2>/dev/null || echo 'export PATH="/opt/homebrew/opt/python@3.12/libexec/bin:/opt/homebrew/bin:/opt/homebrew/sbin:$PATH"' >> "$HOME/.zprofile"
grep -Fq '/opt/homebrew/bin' "$HOME/.bashrc" 2>/dev/null || echo 'export PATH="/opt/homebrew/opt/python@3.12/libexec/bin:/opt/homebrew/bin:/opt/homebrew/sbin:$PATH"' >> "$HOME/.bashrc"

brew cleanup -s >/dev/null 2>&1 || true

echo "==> Verifying installed tools:"
cmake --version | sed -n '1p'
ninja --version
glslc --version | sed -n '1p'
spirv-val --version | sed -n '1p'
ccache --version | sed -n '1p'
python3 --version
gh --version | sed -n '1p'
git lfs version
"$HOME/vcpkg/vcpkg" --version | sed -n '1p'
ls -la "$HOME/actions-runner/config.sh" "$HOME/actions-runner/run.sh"
GUEST_EOF
  tart exec "$BASE_VM" /bin/bash -c '/tmp/octarine-provision.sh && rm -f /tmp/octarine-provision.sh'

  log "Shutting down provisioned base VM ${BASE_VM}..."
  stop_vm "$BASE_VM" "$PROVISION_VM_PID"
  PROVISION_VM_PID=""
  trap - EXIT INT TERM
  log "Base VM ${BASE_VM} is ready."
}

mint_registration_token() {
  local repo="$1"
  local env_token="${!TOKEN_ENV:-}"
  if [ -n "$env_token" ]; then
    printf '%s' "$env_token"
    return 0
  fi

  command -v gh >/dev/null 2>&1 || die "gh CLI not found and ${TOKEN_ENV} is empty."

  local token=""
  if [ -n "$GH_USER" ]; then
    local auth_tok
    auth_tok="$(gh auth token --user "$GH_USER" 2>/dev/null)" || die "Could not read gh auth token for user '${GH_USER}'."
    if token="$(GH_TOKEN="$auth_tok" gh api -X POST "repos/${repo}/actions/runners/registration-token" --jq '.token // empty' 2>/dev/null)" && [ -n "$token" ]; then
      printf '%s' "$token"
      return 0
    fi
    die "gh user '${GH_USER}' could not mint a runner registration token for ${repo}."
  fi

  # Try active gh account first (only accept token on exit code 0).
  if token="$(gh api -X POST "repos/${repo}/actions/runners/registration-token" --jq '.token // empty' 2>/dev/null)" && [ -n "$token" ]; then
    printf '%s' "$token"
    return 0
  fi

  # Fallback: check any other logged-in github.com account in `gh auth status`.
  local users
  users="$(gh auth status 2>&1 | sed -n 's/.*account \([^ ]*\) .*/\1/p' | sort -u)"
  local u auth_tok
  for u in $users; do
    auth_tok="$(gh auth token --user "$u" 2>/dev/null || true)"
    [ -n "$auth_tok" ] || continue
    if token="$(GH_TOKEN="$auth_tok" gh api -X POST "repos/${repo}/actions/runners/registration-token" --jq '.token // empty' 2>/dev/null)" && [ -n "$token" ]; then
      log "Minted registration token for ${repo} using gh account '${u}'."
      printf '%s' "$token"
      return 0
    fi
  done

  die "Failed to mint a runner registration token for ${repo}. Ensure an authenticated gh account has admin access, or pass ${TOKEN_ENV}=<token>."
}

run_ephemeral_job() {
  local seq="$1"
  local reg_token
  reg_token="$(mint_registration_token "$REPO")"

  if [ "$DRY_RUN" -eq 1 ]; then
    log "Dry run OK: base VM '${BASE_VM}' exists and registration token minted for ${REPO}."
    return 0
  fi

  local vm_name="octarine-ephemeral-$$-${seq}"
  local runner_name="${NAME_PREFIX}-$$-${seq}"

  log "Cloning ${BASE_VM} -> ${vm_name} (APFS copy-on-write)..."
  tart clone "$BASE_VM" "$vm_name"
  ACTIVE_VM="$vm_name"

  tart set "$vm_name" --cpu "$CPU" --memory "$MEMORY"

  local run_args=(
    --no-graphics
    --no-audio
    --no-clipboard
    --no-usb-accessories
    --root-disk-opts=caching=cached,sync=none
  )
  if [ "$USE_SOFTNET" -eq 1 ]; then
    run_args+=(--net-softnet)
  fi
  if [ -n "$CACHE_DIR" ]; then
    mkdir -p "$CACHE_DIR"
    run_args+=(--dir="runner-cache:${CACHE_DIR}")
  fi

  log "Starting ephemeral VM ${vm_name} (${CPU} vCPU, ${MEMORY} MB RAM)..."
  tart run "${run_args[@]}" "$vm_name" >/dev/null 2>&1 &
  ACTIVE_VM_PID=$!

  wait_for_guest "$vm_name" "$ACTIVE_VM_PID"

  log "Registering ephemeral runner '${runner_name}' on ${REPO} (labels: ${LABEL})..."
  # Pass registration token over stdin so it never appears in host or guest argv.
  if ! printf '%s\n' "$reg_token" | tart exec -i "$vm_name" /bin/bash -c '
    set -euo pipefail
    IFS= read -r reg_token
    cd "$4"
    ./config.sh \
      --url "https://github.com/$1" \
      --token "$reg_token" \
      --name "$2" \
      --labels "$3" \
      --ephemeral \
      --unattended \
      --replace </dev/null
  ' -- "$REPO" "$runner_name" "$LABEL" "$RUNNER_DIR"
  then
    cleanup_ephemeral
    die "Runner registration failed inside ${vm_name}."
  fi
  unset reg_token

  log "Runner '${runner_name}' listening for one job on ${REPO}..."
  local rc=0
  # Run in background + wait so Bash traps INT/TERM immediately instead of blocking.
  tart exec "$vm_name" /bin/bash -lc "cd '${RUNNER_DIR}' && ./run.sh" &
  ACTIVE_EXEC_PID=$!
  wait "$ACTIVE_EXEC_PID" || rc=$?
  ACTIVE_EXEC_PID=""
  log "Runner '${runner_name}' exited with status ${rc}."

  cleanup_ephemeral
  return 0
}

if [ "$MODE" = "provision" ]; then
  provision_base_vm
  exit 0
fi

[ -n "$REPO" ] || die "--repo <owner/repo> is required (or pass --provision)."
vm_exists "$BASE_VM" || die "Base VM '${BASE_VM}' not found. Run: $0 --provision"

trap on_signal INT TERM
trap cleanup_ephemeral EXIT

seq=1
while [ "$STOP_REQUESTED" -eq 0 ]; do
  run_ephemeral_job "$seq"
  if [ "$ONCE" -eq 1 ] || [ "$DRY_RUN" -eq 1 ]; then
    break
  fi
  seq=$((seq + 1))
  sleep 2
done
