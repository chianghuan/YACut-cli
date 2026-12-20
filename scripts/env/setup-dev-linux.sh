#!/usr/bin/env bash
# Idempotent Linux development environment setup for YACut (apt / dnf).
set -euo pipefail

DRY_RUN=0

usage() {
  cat <<'EOF'
Usage: setup-dev-linux.sh [--dry-run] [-h|--help]

Installs/verifies YACut build dependencies on Linux (apt-get or dnf) and runs
scripts/env/check-env.py.
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --dry-run)
      DRY_RUN=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "ERROR: Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CHECK_ENV_SCRIPT="${SCRIPT_DIR}/check-env.py"

SUDO=""
if [[ "${EUID:-$(id -u)}" -ne 0 ]] && command -v sudo >/dev/null 2>&1; then
  SUDO="sudo"
fi

run_cmd() {
  if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "[dry-run] $*"
  else
    echo "[setup] $*"
    "$@"
  fi
}

echo "YACut Linux Dev Setup"

if command -v apt-get >/dev/null 2>&1; then
  APT_PACKAGES=(
    build-essential
    g++
    git
    cmake
    ninja-build
    pkg-config
    python3
    ffmpeg
    libavformat-dev
    libavcodec-dev
    libavutil-dev
    libswresample-dev
    libopencolorio-dev
    libvulkan-dev
    glslang-tools
  )
  run_cmd ${SUDO} apt-get update
  run_cmd ${SUDO} apt-get install -y "${APT_PACKAGES[@]}"
elif command -v dnf >/dev/null 2>&1; then
  DNF_PACKAGES=(
    gcc-c++
    git
    cmake
    ninja-build
    pkgconf-pkg-config
    python3
    ffmpeg-free-devel
    OpenColorIO-devel
    vulkan-headers
    vulkan-loader-devel
    glslang
  )
  run_cmd ${SUDO} dnf install -y "${DNF_PACKAGES[@]}"
else
  echo "ERROR: Unsupported Linux distribution (neither apt-get nor dnf found)." >&2
  exit 1
fi

run_cmd python3 "$CHECK_ENV_SCRIPT"
echo "Linux development environment setup complete."
