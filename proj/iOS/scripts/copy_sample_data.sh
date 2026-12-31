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
BUNDLED_FONTS_DEST="${TARGET_BUILD_DIR}/${UNLOCALIZED_RESOURCES_FOLDER_PATH}/share/yacut/fonts"
mkdir -p "${DEST_ROOT}/drafts" "${BUNDLED_FONTS_DEST}"

rsync -a --delete "${ROOT_DIR}/assets/fonts/" "${BUNDLED_FONTS_DEST}/"
rsync -a --delete "${ROOT_DIR}/tests/data/media-720p/" "${DEST_ROOT}/media-720p/"
rsync -a --delete "${ROOT_DIR}/tests/data/fonts/" "${DEST_ROOT}/fonts/"
rsync -a --delete "${ROOT_DIR}/tests/data/packages/" "${DEST_ROOT}/packages/"
rsync -a --delete "${ROOT_DIR}/tests/data/subtitles/" "${DEST_ROOT}/subtitles/"
rsync -a --delete "${ROOT_DIR}/assets/effects/" "${DEST_ROOT}/effects/"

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
  29-preview-skia-mask-plaintext-yafx-720p.json
  30-preview-generator-lua-vector-multi-outlet-720p.json
  31-preview-bundled-effects-showcase-720p.json
)

for draft in "${DRAFTS[@]}"; do
  # iOS Demo 以 SampleData/drafts 为 resourceRoot：将基于 repo 根或 tests/data 根的相对路径
  # 统一改写为相对 SampleData/drafts（../media-720p, ../packages, ../effects）。
  sed \
    -e 's|"tests/data/media-720p/|"../media-720p/|g' \
    -e 's|"tests/data/packages/|"../packages/|g' \
    -e 's|"tests/data/fonts/|"../fonts/|g' \
    -e 's|"tests/data/subtitles/|"../subtitles/|g' \
    -e 's|"assets/effects/|"../effects/|g' \
    -e 's|"media-720p/|"../media-720p/|g' \
    -e 's|"packages/|"../packages/|g' \
    -e 's|"fonts/|"../fonts/|g' \
    -e 's|"subtitles/|"../subtitles/|g' \
    "${ROOT_DIR}/tests/data/drafts/${draft}" > "${DEST_ROOT}/drafts/${draft}"
done
