#!/usr/bin/env bash
# 一键构建 YACut Android SDK（:yacut-sdk）与预览 App（:app）。
# 自动确保纯 LGPL FFmpeg 已构建，配置 JDK 17 / Android SDK / CMake，并支持可选安装启动。
#
# 用法：
#   ./scripts/android/build-android-preview.sh                    # 构建 :yacut-sdk:assembleDebug + :app:assembleDebug
#   ./scripts/android/build-android-preview.sh --release          # 构建 Release 变体
#   ./scripts/android/build-android-preview.sh --sdk-only         # 仅构建 :yacut-sdk AAR
#   ./scripts/android/build-android-preview.sh --abi arm64-v8a    # 指定 FFmpeg ABI（默认 arm64-v8a）
#   ./scripts/android/build-android-preview.sh --run              # 构建完成后通过 adb 安装并启动预览 App

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
ANDROID_DIR="${ROOT_DIR}/proj/Android"

VARIANT="Debug"
ABI="arm64-v8a"
SDK_ONLY=0
RUN_APP=0
APP_ID="com.yacut.preview"
MAIN_ACTIVITY="com.yacut.preview.MainActivity"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --debug) VARIANT="Debug"; shift ;;
    --release) VARIANT="Release"; shift ;;
    --sdk-only) SDK_ONLY=1; shift ;;
    --abi) ABI="$2"; shift 2 ;;
    --run) RUN_APP=1; shift ;;
    -h|--help)
      sed -n '2,10p' "$0"
      exit 0
      ;;
    *)
      echo "未知参数: $1" >&2
      exit 2
      ;;
  esac
done

# 1. 自动探测 JDK 17（兼容 Homebrew openjdk@17 与系统 JAVA_HOME）
if [[ -z "${JAVA_HOME:-}" || ! -x "${JAVA_HOME}/bin/java" ]]; then
  for jdk_candidate in \
    "${HOME}/.homebrew/opt/openjdk@17/libexec/openjdk.jdk/Contents/Home" \
    "${HOME}/.homebrew/opt/openjdk@17" \
    "/opt/homebrew/opt/openjdk@17/libexec/openjdk.jdk/Contents/Home" \
    "/usr/local/opt/openjdk@17/libexec/openjdk.jdk/Contents/Home"; do
    if [[ -x "${jdk_candidate}/bin/java" ]]; then
      export JAVA_HOME="${jdk_candidate}"
      break
    fi
  done
fi

# 2. 自动探测 Android SDK
SDK_ROOT="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}"
if [[ -z "${SDK_ROOT}" ]]; then
  for sdk_candidate in "${HOME}/Library/Android/sdk" "${HOME}/Android/Sdk"; do
    if [[ -d "${sdk_candidate}" ]]; then
      SDK_ROOT="${sdk_candidate}"
      break
    fi
  done
fi
if [[ -z "${SDK_ROOT}" || ! -d "${SDK_ROOT}" ]]; then
  echo "[android-preview] 错误：未找到 Android SDK，请设置 ANDROID_HOME。" >&2
  exit 1
fi
export ANDROID_HOME="${SDK_ROOT}"
export ANDROID_SDK_ROOT="${SDK_ROOT}"

# 3. 确保 local.properties 包含 sdk.dir，且在 SDK 缺少 CMake >= 3.25 时写入 cmake.dir 指向宿主机 CMake
ensure_local_properties() {
  local local_props="${ANDROID_DIR}/local.properties"
  if [[ ! -f "${local_props}" ]]; then
    echo "sdk.dir=${SDK_ROOT}" > "${local_props}"
  elif ! grep -q '^sdk\.dir=' "${local_props}"; then
    echo "sdk.dir=${SDK_ROOT}" >> "${local_props}"
  fi

  # 检查 Android SDK 是否已安装 >= 3.25 的 CMake；若无则自动使用宿主机 CMake（需 >= 3.25）
  local has_modern_sdk_cmake=0
  if [[ -d "${SDK_ROOT}/cmake" ]]; then
    for ver_dir in "${SDK_ROOT}/cmake"/*; do
      local ver
      ver="$(basename "${ver_dir}")"
      if [[ "${ver}" =~ ^([0-9]+)\.([0-9]+) ]]; then
        local maj="${BASH_REMATCH[1]}"
        local min="${BASH_REMATCH[2]}"
        if (( maj > 3 || (maj == 3 && min >= 25) )); then
          has_modern_sdk_cmake=1
          break
        fi
      fi
    done
  fi

  if [[ "${has_modern_sdk_cmake}" -eq 0 ]] && ! grep -q '^cmake\.dir=' "${local_props}"; then
    local cmake_bin
    cmake_bin="$(command -v cmake || true)"
    if [[ -n "${cmake_bin}" ]]; then
      local cmake_prefix
      cmake_prefix="$(cd "$(dirname "${cmake_bin}")/.." && pwd)"
      echo "cmake.dir=${cmake_prefix}" >> "${local_props}"
      echo "[android-preview] Android SDK 无 CMake >= 3.25，已自动配置 cmake.dir=${cmake_prefix}"
    fi
  fi
}

ensure_local_properties

# 4. 确保纯 LGPL FFmpeg 已构建
echo "==> [1/2] 确保纯 LGPL FFmpeg (${ABI}) 已就绪 ..."
"${SCRIPT_DIR}/build-ffmpeg-android.sh" --abi "${ABI}"

# 5. 通过 Gradle Wrapper 构建
GRADLEW="${ANDROID_DIR}/gradlew"
if [[ ! -x "${GRADLEW}" ]]; then
  chmod +x "${GRADLEW}"
fi

TASKS=(":yacut-sdk:assemble${VARIANT}")
if [[ "${SDK_ONLY}" -eq 0 ]]; then
  TASKS+=(":app:assemble${VARIANT}")
fi

echo "==> [2/2] 运行 Gradle 任务: ${TASKS[*]}"
(
  cd "${ANDROID_DIR}"
  ./gradlew "${TASKS[@]}"
)

VARIANT_LOWER="$(echo "${VARIANT}" | tr '[:upper:]' '[:lower:]')"
AAR_PATH="${ANDROID_DIR}/yacut-sdk/build/outputs/aar/yacut-sdk-${VARIANT_LOWER}.aar"
if [[ -f "${AAR_PATH}" ]]; then
  echo "==> SDK AAR 构建成功: ${AAR_PATH}"
fi

if [[ "${SDK_ONLY}" -eq 1 ]]; then
  exit 0
fi

APK_PATH="${ANDROID_DIR}/app/build/outputs/apk/${VARIANT_LOWER}/app-${VARIANT_LOWER}.apk"
if [[ ! -f "${APK_PATH}" ]]; then
  APK_PATH="$(find "${ANDROID_DIR}/app/build/outputs/apk/${VARIANT_LOWER}" -maxdepth 1 -name '*.apk' 2>/dev/null | head -n 1 || true)"
fi
if [[ -n "${APK_PATH}" && -f "${APK_PATH}" ]]; then
  echo "==> Preview APK 构建成功: ${APK_PATH}"
else
  echo "[android-preview] 警告：未找到预期的 APK 产物。" >&2
fi

if [[ "${RUN_APP}" -eq 1 ]]; then
  ADB_BIN="$(command -v adb || echo "${SDK_ROOT}/platform-tools/adb")"
  if [[ ! -x "${ADB_BIN}" ]]; then
    echo "[android-preview] 错误：未找到 adb。" >&2
    exit 1
  fi
  if ! "${ADB_BIN}" devices | awk 'NR>1 && $2=="device" {found=1} END {exit !found}'; then
    echo "[android-preview] 错误：未检测到已连接的 Android 真机或运行中的模拟器。" >&2
    exit 1
  fi
  echo "==> 安装并启动 ${APP_ID}/${MAIN_ACTIVITY} ..."
  "${ADB_BIN}" install -r "${APK_PATH}"
  "${ADB_BIN}" shell am start -n "${APP_ID}/${MAIN_ACTIVITY}"
fi
