#!/usr/bin/env bash
set -euo pipefail

# ---------------------------------------------------------------------------
# Vibe-AI-Router installer
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/USERNAME/Vibe-AI-Router/main/install.sh | sudo bash
# Optional env overrides:
#   GITHUB_USER=myuser BRANCH=main INSTALL_DIR=/opt/vibe-ai-router ENABLE_SERVICE=1
# ---------------------------------------------------------------------------

GITHUB_USER="${GITHUB_USER:-USERNAME}"
REPO_NAME="${REPO_NAME:-Vibe-AI-Router}"
BRANCH="${BRANCH:-main}"
REPO_URL="${REPO_URL:-https://github.com/${GITHUB_USER}/${REPO_NAME}.git}"

INSTALL_DIR="${INSTALL_DIR:-/opt/vibe-ai-router}"
BIN_DIR="${BIN_DIR:-/usr/local/bin}"
BUILD_TYPE="${BUILD_TYPE:-Release}"
ENABLE_SERVICE="${ENABLE_SERVICE:-0}"
SERVICE_NAME="${SERVICE_NAME:-vibe-ai-router}"

log()  { printf '\033[1;34m[vibe-install]\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33m[warn]\033[0m %s\n' "$*" >&2; }
die()  { printf '\033[1;31m[error]\033[0m %s\n' "$*" >&2; exit 1; }

require_root() {
  if [ "$(id -u)" -ne 0 ]; then
    die "Please run as root (e.g., curl -fsSL ... | sudo bash)."
  fi
}

detect_os() {
  OS="$(uname -s)"
  case "$OS" in
    Linux)  PKG_OS="linux" ;;
    Darwin) PKG_OS="macos" ;;
    *)      die "Unsupported operating system: $OS" ;;
  esac
}

install_deps() {
  log "Checking build and runtime dependencies..."

  if [ "$PKG_OS" = "macos" ]; then
    command -v brew >/dev/null 2>&1 || die "Homebrew is required on macOS. Install it from https://brew.sh"
    brew update
    brew install cmake ninja git python3 curl
    return
  fi

  if command -v apt-get >/dev/null 2>&1; then
    export DEBIAN_FRONTEND=noninteractive
    apt-get update -y
    apt-get install -y --no-install-recommends \
      build-essential cmake ninja-build git python3 python3-pip curl ca-certificates
  elif command -v dnf >/dev/null 2>&1; then
    dnf install -y gcc gcc-c++ cmake ninja-build git python3 curl ca-certificates
  elif command -v pacman >/dev/null 2>&1; then
    pacman -Sy --noconfirm --needed base-devel cmake ninja git python curl ca-certificates
  elif command -v apk >/dev/null 2>&1; then
    apk add --no-cache build-base cmake ninja git python3 curl ca-certificates bash
  else
    die "No supported package manager found (apt-get, dnf, pacman, apk, or brew)."
  fi
}

sync_source() {
  if [ "$GITHUB_USER" = "USERNAME" ] && [ "$REPO_URL" = "https://github.com/USERNAME/Vibe-AI-Router.git" ]; then
    warn "GITHUB_USER is still set to USERNAME; update it or pass GITHUB_USER=<you>."
  fi

  mkdir -p "$(dirname "$INSTALL_DIR")"
  TMP_CONFIG=""

  # Preserve existing config.json across upgrades
  if [ -f "${INSTALL_DIR}/config.json" ]; then
    TMP_CONFIG="$(mktemp)"
    cp "${INSTALL_DIR}/config.json" "$TMP_CONFIG"
    log "Backed up existing config.json to ${TMP_CONFIG}"
  fi

  if [ -d "${INSTALL_DIR}/.git" ]; then
    log "Updating existing repository in ${INSTALL_DIR}..."
    git -C "$INSTALL_DIR" fetch --depth=1 origin "$BRANCH"
    git -C "$INSTALL_DIR" checkout -B "$BRANCH" "origin/${BRANCH}"
  else
    log "Cloning ${REPO_URL} (branch: ${BRANCH}) into ${INSTALL_DIR}..."
    rm -rf "$INSTALL_DIR"
    git clone --depth=1 --branch "$BRANCH" "$REPO_URL" "$INSTALL_DIR"
  fi

  if [ -n "$TMP_CONFIG" ] && [ -f "$TMP_CONFIG" ]; then
    if [ ! -f "${INSTALL_DIR}/config.json" ]; then
      mv "$TMP_CONFIG" "${INSTALL_DIR}/config.json"
    else
      cp "$TMP_CONFIG" "${INSTALL_DIR}/config.json.bak"
      rm -f "$TMP_CONFIG"
      warn "Kept repo config.json; your previous config was saved to config.json.bak"
    fi
  fi
}

cpu_count() {
  if command -v nproc >/dev/null 2>&1; then
    nproc
  elif command -v sysctl >/dev/null 2>&1; then
    sysctl -n hw.ncpu
  else
    echo 2
  fi
}

build_project() {
  local build_dir="${INSTALL_DIR}/build"
  local jobs
  jobs="$(cpu_count)"

  log "Configuring CMake (${BUILD_TYPE})..."
  cmake -S "$INSTALL_DIR" -B "$build_dir" -G Ninja -DCMAKE_BUILD_TYPE="$BUILD_TYPE" 2>/dev/null \
    || cmake -S "$INSTALL_DIR" -B "$build_dir" -DCMAKE_BUILD_TYPE="$BUILD_TYPE"

  log "Building targets with ${jobs} parallel jobs..."
  cmake --build "$build_dir" --parallel "$jobs"
}

install_binaries_and_launcher() {
  local build_dir="${INSTALL_DIR}/build"
  mkdir -p "$BIN_DIR"

  # Auto-discover built executables so the script doesn't guess exact CMake target names
  local found_bins=()
  while IFS= read -r -d '' bin; do
    found_bins+=("$bin")
  done < <(find "$build_dir" -maxdepth 3 -type f -perm -111 ! -name '*.so*' ! -name '*.dylib*' -print0)

  for bin in "${found_bins[@]}"; do
    local base
    base="$(basename "$bin")"
    case "$base" in
      *router*|*telemetry*|*vibe*)
        install -m 0755 "$bin" "${BIN_DIR}/${base}"
        log "Installed ${BIN_DIR}/${base}"
        ;;
    esac
  done

  if [ -f "${INSTALL_DIR}/start.sh" ]; then
    chmod +x "${INSTALL_DIR}/start.sh"
  fi

  # Create a global wrapper that runs start.sh from INSTALL_DIR so relative paths
  # (config.json, webui/, etc.) always resolve.
  cat > "${BIN_DIR}/vibe-ai-router" <<EOF
#!/usr/bin/env bash
set -euo pipefail
cd "${INSTALL_DIR}"
if [ -x "./start.sh" ]; then
  exec ./start.sh "\$@"
else
  exec python3 webui/server.py "\$@"
fi
EOF
  chmod 0755 "${BIN_DIR}/vibe-ai-router"
  log "Installed wrapper ${BIN_DIR}/vibe-ai-router"
}

setup_systemd_service() {
  if [ "$PKG_OS" != "linux" ] || ! command -v systemctl >/dev/null 2>&1; then
    return
  fi

  if [ "$ENABLE_SERVICE" != "1" ]; then
    return
  fi

  local unit_path="/etc/systemd/system/${SERVICE_NAME}.service"
  log "Creating systemd service at ${unit_path}..."

  cat > "$unit_path" <<EOF
[Unit]
Description=Vibe AI Router & WebUI
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
WorkingDirectory=${INSTALL_DIR}
ExecStart=${BIN_DIR}/vibe-ai-router
Restart=on-failure
RestartSec=5

[Install]
WantedBy=multi-user.target
EOF

  systemctl daemon-reload
  systemctl enable --now "$SERVICE_NAME"
  log "Enabled and started ${SERVICE_NAME}.service"
}

main() {
  require_root
  detect_os
  install_deps
  sync_source
  build_project
  install_binaries_and_launcher
  setup_systemd_service

  cat <<EOF

Done. Vibe-AI-Router is installed in: ${INSTALL_DIR}
  - Config:  ${INSTALL_DIR}/config.json
  - WebUI:   ${INSTALL_DIR}/webui/server.py
  - Command: vibe-ai-router

EOF
}

main "$@"