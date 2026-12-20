#!/usr/bin/env bash
# Idempotent macOS development environment setup for YACut (Homebrew).
set -euo pipefail

DRY_RUN=0

usage() {
  cat <<'EOF'
Usage: setup-dev-macos.sh [--dry-run] [-h|--help]

Installs/verifies YACut build dependencies on macOS via Homebrew and runs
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

run_cmd() {
  if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "[dry-run] $*"
  else
    echo "[setup] $*"
    "$@"
  fi
}

echo "YACut macOS Dev Setup (Homebrew)"

if ! xcode-select -p >/dev/null 2>&1; then
  if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "[dry-run] xcode-select --install"
  else
    echo "ERROR: Xcode Command Line Tools not installed. Run 'xcode-select --install' first." >&2
    exit 1
  fi
fi

if ! command -v brew >/dev/null 2>&1; then
  if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "[dry-run] Homebrew not found; would require installation from https://brew.sh/"
  else
    echo "ERROR: Homebrew is not installed. Visit https://brew.sh/ and re-run." >&2
    exit 1
  fi
fi

PACKAGES=(
  git
  cmake
  ninja
  pkg-config
  ffmpeg
  opencolorio
  python@3
)

for pkg in "${PACKAGES[@]}"; do
  if command -v brew >/dev/null 2>&1 && brew list --versions "$pkg" >/dev/null 2>&1; then
    echo "[ok] Already installed: $pkg"
  else
    run_cmd brew install "$pkg"
  fi
done

if command -v brew >/dev/null 2>&1; then
  BREW_PREFIX="$(brew --prefix)"
  export PATH="${BREW_PREFIX}/bin:${PATH}"
  export PKG_CONFIG_PATH="${BREW_PREFIX}/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
fi

run_cmd python3 "$CHECK_ENV_SCRIPT"
echo "macOS development environment setup complete."
