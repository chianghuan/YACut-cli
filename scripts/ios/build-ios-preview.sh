#!/usr/bin/env bash
set -euo pipefail

# 通过 proj/iOS/YACut.xcworkspace 构建 YACut.framework / YACutPreview.app（最低兼容 iOS 15.0）。
# 用法：
#   scripts/ios/build-ios-preview.sh --sim              # 编译模拟器 YACut.framework + YACutPreview.app
#   scripts/ios/build-ios-preview.sh --sim --run        # 编译并在 iOS 模拟器启动预览
#   scripts/ios/build-ios-preview.sh --device           # 编译真机 YACut.framework + YACutPreview.app（无签名）
#   scripts/ios/build-ios-preview.sh --device --team X  # 使用指定 Team ID 签名编译真机包
#   scripts/ios/build-ios-preview.sh --framework --sim  # 仅编译 YACut.framework
#   scripts/ios/build-ios-preview.sh --xcframework      # 打包双切片 YACut.xcframework

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
WORKSPACE="${ROOT_DIR}/proj/iOS/YACut.xcworkspace"

TARGET="sim"
SCHEME="YACutPreview"
RUN_SIM=0
BUILD_XCFRAMEWORK=0
CONFIG="Debug"
TEAM_ID=""
SIM_UDID=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --sim) TARGET="sim"; shift ;;
    --device) TARGET="device"; shift ;;
    --framework) SCHEME="YACut"; shift ;;
    --xcframework) BUILD_XCFRAMEWORK=1; shift ;;
    --run) RUN_SIM=1; shift ;;
    --release) CONFIG="Release"; shift ;;
    --debug) CONFIG="Debug"; shift ;;
    --team) TEAM_ID="$2"; shift 2 ;;
    --udid) SIM_UDID="$2"; shift 2 ;;
    -h|--help)
      sed -n '4,12p' "$0"
      exit 0
      ;;
    *)
      echo "未知参数: $1" >&2
      exit 1
      ;;
  esac
done

if [[ "${BUILD_XCFRAMEWORK}" -eq 1 ]]; then
  exec "${ROOT_DIR}/proj/iOS/scripts/build_xcframework.sh" "${CONFIG}"
fi

if [[ "${TARGET}" == "sim" ]]; then
  SDK_NAME="iphonesimulator"
  DEST="generic/platform=iOS Simulator"
  DERIVED_DATA="${ROOT_DIR}/build/ios-preview-sim-dd"
else
  SDK_NAME="iphoneos"
  DEST="generic/platform=iOS"
  DERIVED_DATA="${ROOT_DIR}/build/ios-preview-device-dd"
fi

XCODEBUILD_ARGS=(
  -workspace "${WORKSPACE}"
  -scheme "${SCHEME}"
  -configuration "${CONFIG}"
  -sdk "${SDK_NAME}"
  -destination "${DEST}"
  -derivedDataPath "${DERIVED_DATA}"
  ARCHS=arm64
  ONLY_ACTIVE_ARCH=YES
)

if [[ -n "${TEAM_ID}" ]]; then
  XCODEBUILD_ARGS+=(DEVELOPMENT_TEAM="${TEAM_ID}" CODE_SIGN_STYLE=Automatic)
else
  XCODEBUILD_ARGS+=(CODE_SIGNING_ALLOWED=NO CODE_SIGNING_REQUIRED=NO)
fi

echo "==> 构建 proj/iOS/YACut.xcworkspace (${SCHEME} / ${SDK_NAME} / ${CONFIG})"
xcodebuild "${XCODEBUILD_ARGS[@]}" build

if [[ "${SCHEME}" == "YACut" ]]; then
  FW_PATH="${DERIVED_DATA}/Build/Products/${CONFIG}-${SDK_NAME}/YACut.framework"
  if [[ ! -d "${FW_PATH}" ]]; then
    echo "未找到构建产物: ${FW_PATH}" >&2
    exit 1
  fi
  echo "==> Framework 构建成功: ${FW_PATH}"
  exit 0
fi

APP_PATH="${DERIVED_DATA}/Build/Products/${CONFIG}-${SDK_NAME}/YACutPreview.app"
if [[ ! -d "${APP_PATH}" ]]; then
  echo "未找到构建产物: ${APP_PATH}" >&2
  exit 1
fi
echo "==> 构建成功: ${APP_PATH}"

if [[ "${RUN_SIM}" -eq 1 ]]; then
  if [[ "${TARGET}" != "sim" ]]; then
    echo "--run 仅支持 --sim 模式" >&2
    exit 1
  fi

  if [[ -z "${SIM_UDID}" ]]; then
    SIM_UDID="$(xcrun simctl list devices available | awk -F '[()]' '/iPhone/ {print $2; exit}')"
  fi
  if [[ -z "${SIM_UDID}" ]]; then
    echo "未找到可用的 iPhone 模拟器" >&2
    exit 1
  fi

  echo "==> 启动模拟器 ${SIM_UDID}"
  xcrun simctl boot "${SIM_UDID}" 2>/dev/null || true
  SIM_APP="$(xcode-select -p)/Applications/Simulator.app"
  if [[ -d "${SIM_APP}" ]]; then
    open -a "${SIM_APP}"
  else
    open -a Simulator 2>/dev/null || true
  fi
  xcrun simctl bootstatus "${SIM_UDID}" -b
  xcrun simctl install "${SIM_UDID}" "${APP_PATH}"
  xcrun simctl launch "${SIM_UDID}" com.yacut.preview.ios
  echo "==> 已在模拟器启动 YACutPreview (com.yacut.preview.ios)"
fi
