#!/usr/bin/env bash
set -euo pipefail

# Xcode Post-build Run Script:
# 将 720p 内置示例草稿、素材、字体与特效包同步进 .app/SampleData，保持与 tests/data 一致的相对路径。

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../../.." && pwd)"

if [[ -z "${TARGET_BUILD_DIR:-}" || -z "${UNLOCALIZED_RESOURCES_FOLDER_PATH:-}" ]]; then
  echo "error: 需在 Xcode Build Phase 环境下运行" >&2
  exit 1
fi

DEST_ROOT="${TARGET_BUILD_DIR}/${UNLOCALIZED_RESOURCES_FOLDER_PATH}/SampleData"
mkdir -p "${DEST_ROOT}/drafts"

rsync -a --delete "${ROOT_DIR}/tests/data/media-720p/" "${DEST_ROOT}/media-720p/"
rsync -a --delete "${ROOT_DIR}/tests/data/fonts/" "${DEST_ROOT}/fonts/"
rsync -a --delete "${ROOT_DIR}/tests/data/packages/" "${DEST_ROOT}/packages/"
rsync -a --delete "${ROOT_DIR}/tests/data/subtitles/" "${DEST_ROOT}/subtitles/"

DRAFTS=(
  09-preview-reverse-edit-720p.json
  10-preview-video-embedded-audio-720p.json
  12-preview-image-overlay-720p.json
  13-preview-renderplan-overlap-720p.json
  14-preview-phase-b-transform-rotation-720p.json
  15-preview-phase-b-crop-opacity-720p.json
  16-preview-phase-b-audio-ducking-720p.json
  17-preview-yafx-burn-wipe-720p.json
  18-preview-yafx-lua-burn-wipe-720p.json
  19-preview-yafx-multipass-glow-720p.json
  20-preview-yafx-clip-effect-720p.json
  21-preview-blend-stretch-loudness-720p.json
  23-preview-text-rich-spans-720p.json
  24-preview-text-layered-pip-720p.json
  25-preview-subtitle-burnin-720p.json
  26-preview-text-yafx-and-subtitle-720p.json
  27-preview-rtl-arabic-bidi-720p.json
  28-preview-subtitle-spans-720p.json
)

for draft in "${DRAFTS[@]}"; do
  cp -f "${ROOT_DIR}/tests/data/drafts/${draft}" "${DEST_ROOT}/drafts/${draft}"
done
