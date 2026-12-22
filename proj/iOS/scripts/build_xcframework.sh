#!/usr/bin/env bash
set -euo pipefail

# 一键打包分发版 YACut.xcframework（包含 iphoneos arm64 + iphonesimulator arm64 双切片）。
# 输出路径：build/ios-xcframework/YACut.xcframework

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../../.." && pwd)"
WORKSPACE="${ROOT_DIR}/proj/iOS/YACut.xcworkspace"

CONFIG="${1:-Release}"
OUT_DIR="${ROOT_DIR}/build/ios-xcframework"
SIM_ARCHIVE="${OUT_DIR}/YACut-iphonesimulator.xcarchive"
DEV_ARCHIVE="${OUT_DIR}/YACut-iphoneos.xcarchive"
XCFRAMEWORK="${OUT_DIR}/YACut.xcframework"

rm -rf "${SIM_ARCHIVE}" "${DEV_ARCHIVE}" "${XCFRAMEWORK}"
mkdir -p "${OUT_DIR}"

echo "==> [1/3] Archive YACut.framework (iphonesimulator / ${CONFIG})"
xcodebuild archive \
  -workspace "${WORKSPACE}" \
  -scheme YACut \
  -configuration "${CONFIG}" \
  -destination "generic/platform=iOS Simulator" \
  -archivePath "${SIM_ARCHIVE}" \
  ARCHS=arm64 \
  ONLY_ACTIVE_ARCH=YES \
  SKIP_INSTALL=NO \
  BUILD_LIBRARY_FOR_DISTRIBUTION=YES \
  CODE_SIGNING_ALLOWED=NO \
  CODE_SIGNING_REQUIRED=NO

echo "==> [2/3] Archive YACut.framework (iphoneos / ${CONFIG})"
xcodebuild archive \
  -workspace "${WORKSPACE}" \
  -scheme YACut \
  -configuration "${CONFIG}" \
  -destination "generic/platform=iOS" \
  -archivePath "${DEV_ARCHIVE}" \
  ARCHS=arm64 \
  ONLY_ACTIVE_ARCH=YES \
  SKIP_INSTALL=NO \
  BUILD_LIBRARY_FOR_DISTRIBUTION=YES \
  CODE_SIGNING_ALLOWED=NO \
  CODE_SIGNING_REQUIRED=NO

echo "==> [3/3] Create YACut.xcframework"
xcodebuild -create-xcframework \
  -framework "${DEV_ARCHIVE}/Products/Library/Frameworks/YACut.framework" \
  -framework "${SIM_ARCHIVE}/Products/Library/Frameworks/YACut.framework" \
  -output "${XCFRAMEWORK}"

echo "==> 打包完成: ${XCFRAMEWORK}"
