#!/usr/bin/env bash
set -euo pipefail

# Xcode Pre-build Run Script:
# 按当前 PLATFORM_NAME (iphonesimulator / iphoneos) 与 CONFIGURATION (Debug / Release)
# 增量编译 YACut C++20 引擎静态库并合并为单文件 libYACutSDK.a，供 Xcode 工程直接链接。

export PATH="/opt/homebrew/bin:/usr/local/bin:${HOME}/.homebrew/bin:${HOME}/homebrew/bin:/Applications/CMake.app/Contents/bin:${PATH}"

if ! command -v cmake >/dev/null 2>&1; then
  echo "error: 未找到 cmake，请先安装 CMake（如 brew install cmake ninja）" >&2
  exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../../.." && pwd)"

PLATFORM="${PLATFORM_NAME:-iphonesimulator}"
CONFIG="${CONFIGURATION:-Debug}"

# 清理 Xcode 注入的环境变量，防止污染 FFmpeg configure/make 或 CMake 交叉编译探测。
unset CC CXX CFLAGS CXXFLAGS LDFLAGS CPPFLAGS SDKROOT \
      MACOSX_DEPLOYMENT_TARGET IPHONEOS_DEPLOYMENT_TARGET \
      MAKEFLAGS ARCHS RC_ARCHS OTHER_CFLAGS OTHER_LDFLAGS

if [[ "${PLATFORM}" == "iphoneos" ]]; then
  FFMPEG_TARGET="device-arm64"
  FFMPEG_ROOT="${ROOT_DIR}/build/ios-deps/ffmpeg/${FFMPEG_TARGET}"
  SYSROOT="iphoneos"
else
  FFMPEG_TARGET="sim-arm64"
  FFMPEG_ROOT="${ROOT_DIR}/build/ios-deps/ffmpeg/${FFMPEG_TARGET}"
  SYSROOT="iphonesimulator"
fi

if [[ "${CONFIG}" == "Release" ]]; then
  CMAKE_BUILD_TYPE="Release"
else
  CMAKE_BUILD_TYPE="Debug"
fi

if [[ ! -f "${FFMPEG_ROOT}/lib/cmake/FFMPEG/FFMPEGConfig.cmake" ]]; then
  echo "[YACutSDK] 未找到 iOS LGPL FFmpeg (${FFMPEG_TARGET})，开始自动下载并交叉编译..."
  "${ROOT_DIR}/scripts/ios/build-ffmpeg-ios.sh" --targets "${FFMPEG_TARGET}"
fi

SDK_BUILD_DIR="${ROOT_DIR}/build/ios-xcode-sdk/${PLATFORM}-${CONFIG}"
GENERATOR="Unix Makefiles"
if command -v ninja >/dev/null 2>&1; then
  GENERATOR="Ninja"
fi

if [[ ! -f "${SDK_BUILD_DIR}/CMakeCache.txt" ]]; then
  echo "[YACutSDK] 配置 CMake (${PLATFORM} / ${CMAKE_BUILD_TYPE} / iOS 15.0+ / ${GENERATOR})"
  cmake -S "${ROOT_DIR}" -B "${SDK_BUILD_DIR}" -G "${GENERATOR}" \
    -DCMAKE_SYSTEM_NAME=iOS \
    -DCMAKE_OSX_SYSROOT="${SYSROOT}" \
    -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=15.0 \
    -DCMAKE_BUILD_TYPE="${CMAKE_BUILD_TYPE}" \
    -DYACUT_BUILD_SHARED=OFF \
    -DYACUT_BUILD_TESTS=OFF \
    -DYACUT_BUILD_IOS_PREVIEW=OFF \
    -DYACUT_ENABLE_OCIO=OFF \
    -DYACUT_ALLOW_GPL_CODECS=OFF \
    -DCMAKE_PREFIX_PATH="${FFMPEG_ROOT}" \
    -DFFMPEG_DIR="${FFMPEG_ROOT}/lib/cmake/FFMPEG"
fi

JOBS="$(sysctl -n hw.ncpu 2>/dev/null || echo 8)"
echo "[YACutSDK] 增量编译 yacut 目标 (${PLATFORM} / ${CMAKE_BUILD_TYPE}, -j${JOBS})"
cmake --build "${SDK_BUILD_DIR}" --target yacut --parallel "${JOBS}"

# 收集全部引擎 + 第三方 + FFmpeg 静态库（排除测试 mock 库），按时间戳增量打包为 libYACutSDK.a。
LIBS=()
while IFS= read -r lib; do
  LIBS+=("${lib}")
done < <(find "${SDK_BUILD_DIR}/src" "${SDK_BUILD_DIR}/third_party" -name '*.a' ! -name '*mock*' | sort)

for ff in libavformat.a libavcodec.a libswresample.a libavutil.a; do
  LIBS+=("${FFMPEG_ROOT}/lib/${ff}")
done

SKIA_ROOT_CACHED="$(awk -F= '/^YACUT_SKIA_ROOT:PATH=/{print $2; exit}' "${SDK_BUILD_DIR}/CMakeCache.txt" 2>/dev/null || true)"
if [[ -n "${SKIA_ROOT_CACHED}" && -f "${SKIA_ROOT_CACHED}/lib/libyacut_skia.a" ]]; then
  LIBS+=("${SKIA_ROOT_CACHED}/lib/libyacut_skia.a")
fi

OUT_LIB="${SDK_BUILD_DIR}/libYACutSDK.a"
NEED_MERGE=0
if [[ ! -f "${OUT_LIB}" ]]; then
  NEED_MERGE=1
else
  for lib in "${LIBS[@]}"; do
    if [[ "${lib}" -nt "${OUT_LIB}" ]]; then
      NEED_MERGE=1
      break
    fi
  done
fi

if [[ "${NEED_MERGE}" -eq 1 ]]; then
  echo "[YACutSDK] 合并 ${#LIBS[@]} 个静态库 -> ${OUT_LIB}"
  TMP_LIB="${OUT_LIB}.tmp.$$"
  xcrun libtool -static -no_warning_for_no_symbols -o "${TMP_LIB}" "${LIBS[@]}"
  mv -f "${TMP_LIB}" "${OUT_LIB}"
else
  echo "[YACutSDK] ${OUT_LIB} 已是最新，跳过合并"
fi
