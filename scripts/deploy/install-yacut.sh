#!/usr/bin/env bash
# Install YACut.CLI from a release .tar.gz archive on Linux or macOS.
#
# Usage:
#   ./install-yacut.sh --archive yacut-0.1.0-linux-x64-agpl.tar.gz \
#       [--prefix /usr/local] [--sha256 <hex|SHA256SUMS.txt>] [--no-symlink]

set -euo pipefail

ARCHIVE=""
PREFIX="/usr/local"
SHA256_INPUT=""
CREATE_SYMLINK=1
ADD_TO_PATH=0

usage() {
    cat <<'EOF'
Usage: install-yacut.sh --archive <path.tar.gz> [options]

Options:
  --archive <file>     Path to yacut-*.tar.gz release archive (required)
  --prefix <dir>       Install prefix (default: /usr/local; installs to <prefix>/lib/yacut)
  --sha256 <val|file>  Optional expected SHA256 hex digest or SHA256SUMS.txt file
  --no-symlink         Do not create <prefix>/bin/yacut symlink
  --add-to-path        Append <prefix>/bin to user shell profile (~/.zprofile / ~/.profile) if missing
  -h, --help           Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --archive)
            ARCHIVE="${2:-}"
            shift 2
            ;;
        --prefix)
            PREFIX="${2:-}"
            shift 2
            ;;
        --sha256)
            SHA256_INPUT="${2:-}"
            shift 2
            ;;
        --no-symlink)
            CREATE_SYMLINK=0
            shift
            ;;
        --add-to-path)
            ADD_TO_PATH=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "[install] ERROR: Unknown argument: $1" >&2
            usage >&2
            exit 1
            ;;
    esac
done

if [[ -z "$ARCHIVE" ]]; then
    echo "[install] ERROR: --archive is required." >&2
    usage >&2
    exit 1
fi

if [[ ! -f "$ARCHIVE" ]]; then
    echo "[install] ERROR: Archive not found: $ARCHIVE" >&2
    exit 1
fi

compute_sha256() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print tolower($1)}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print tolower($1)}'
    else
        echo "[install] ERROR: Neither sha256sum nor shasum found." >&2
        exit 1
    fi
}

if [[ -n "$SHA256_INPUT" ]]; then
    echo "[install] Verifying SHA256 checksum..."
    ARCHIVE_BASE="$(basename "$ARCHIVE")"
    if [[ -f "$SHA256_INPUT" ]]; then
        EXPECTED_SHA="$(awk -v name="$ARCHIVE_BASE" '{f=$2; sub(/^\*/, "", f); sub(/^.*\//, "", f); if (f == name) print tolower($1)}' "$SHA256_INPUT" | head -n 1)"
        if [[ -z "$EXPECTED_SHA" ]]; then
            echo "[install] ERROR: '$ARCHIVE_BASE' not found in '$SHA256_INPUT'." >&2
            exit 1
        fi
    else
        EXPECTED_SHA="$(printf '%s' "$SHA256_INPUT" | tr '[:upper:]' '[:lower:]')"
    fi
    ACTUAL_SHA="$(compute_sha256 "$ARCHIVE")"
    if [[ "$ACTUAL_SHA" != "$EXPECTED_SHA" ]]; then
        echo "[install] ERROR: SHA256 mismatch for $ARCHIVE_BASE" >&2
        echo "  Expected: $EXPECTED_SHA" >&2
        echo "  Actual  : $ACTUAL_SHA" >&2
        exit 1
    fi
    echo "[install] SHA256 verified: $ACTUAL_SHA"
fi

INSTALL_DIR="${PREFIX%/}/lib/yacut"
BIN_DIR="${PREFIX%/}/bin"

STAGING_DIR="$(mktemp -d "${TMPDIR:-/tmp}/yacut-install.XXXXXX")"
trap 'rm -rf "$STAGING_DIR"' EXIT

echo "[install] Extracting $(basename "$ARCHIVE")..."
tar -xzf "$ARCHIVE" -C "$STAGING_DIR"

# Unwrap single top-level directory if present
TOP_ENTRIES=("$STAGING_DIR"/*)
if [[ ${#TOP_ENTRIES[@]} -eq 1 && -d "${TOP_ENTRIES[0]}" ]]; then
    PAYLOAD_ROOT="${TOP_ENTRIES[0]}"
else
    PAYLOAD_ROOT="$STAGING_DIR"
fi

echo "[install] Installing to $INSTALL_DIR..."
rm -rf "$INSTALL_DIR"
mkdir -p "$INSTALL_DIR"
cp -a "$PAYLOAD_ROOT"/. "$INSTALL_DIR"/

YACUT_BIN="$INSTALL_DIR/bin/yacut"
if [[ ! -x "$YACUT_BIN" ]]; then
    echo "[install] ERROR: Expected executable not found: $YACUT_BIN" >&2
    exit 1
fi

if [[ "$CREATE_SYMLINK" -eq 1 ]]; then
    mkdir -p "$BIN_DIR"
    ln -sfn "$YACUT_BIN" "$BIN_DIR/yacut"
    echo "[install] Linked $BIN_DIR/yacut -> $YACUT_BIN"
fi

if [[ "$ADD_TO_PATH" -eq 1 ]]; then
    EXPORT_LINE="export PATH=\"$BIN_DIR:\$PATH\""
    OS_NAME="$(uname -s 2>/dev/null || echo "")"
    SHELL_BASE="$(basename "${SHELL:-}")"
    PROFILE_FILES=()
    if [[ "$OS_NAME" == "Darwin" || "$SHELL_BASE" == "zsh" ]]; then
        PROFILE_FILES+=("$HOME/.zprofile")
        if [[ -f "$HOME/.profile" || "$SHELL_BASE" != "zsh" ]]; then
            PROFILE_FILES+=("$HOME/.profile")
        fi
    else
        PROFILE_FILES+=("$HOME/.profile")
    fi

    for PROFILE_FILE in "${PROFILE_FILES[@]}"; do
        if [[ ! -f "$PROFILE_FILE" ]] || ! grep -Fxq "$EXPORT_LINE" "$PROFILE_FILE"; then
            printf '\n# Added by YACut.CLI installer\n%s\n' "$EXPORT_LINE" >> "$PROFILE_FILE"
            echo "[install] Added $BIN_DIR to $PROFILE_FILE"
        else
            echo "[install] $BIN_DIR is already configured in $PROFILE_FILE"
        fi
    done
fi

echo "[install] Verifying installed binary..."
"$YACUT_BIN" --version
echo "[install] YACut.CLI installed successfully."
