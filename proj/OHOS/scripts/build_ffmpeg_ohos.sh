#!/usr/bin/env bash
# Copyright (c) 2026 Jiang Huan. All rights reserved.
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial
#
# Reproducible cross-compile script for pure-LGPL FFmpeg (avformat / avcodec / swresample / avutil)
# targeting HarmonyOS NEXT (OHOS API 12+) arm64-v8a and x86_64 using the OHOS NDK LLVM toolchain.
# Strictly enforces --disable-gpl --disable-nonfree (matching scripts/android/build-ffmpeg-android.sh).
#
# Usage:
#   ./proj/OHOS/scripts/build_ffmpeg_ohos.sh [options]
#
# Options:
#   --abi <arm64-v8a|x86_64|all>   Target ABI(s) (default: arm64-v8a)
#   --version <ver>                FFmpeg release version (default: 7.1.1)
#   --ndk <path>                   OHOS native SDK root containing llvm/ and sysroot/
#                                  (auto-detected via OHOS_NDK_HOME / OHOS_SDK_NATIVE / DEVECO_SDK_HOME)
#   --deps-prefix <path>           Optional prefix containing prebuilt pkg-config libs (dav1d/vpx/webp/opus)
#   --with-dav1d                   Enable libdav1d (requires pkg-config in --deps-prefix)
#   --with-vpx                     Enable libvpx (requires pkg-config in --deps-prefix)
#   --with-webp                    Enable libwebp (requires pkg-config in --deps-prefix)
#   --with-opus                    Enable libopus (requires pkg-config in --deps-prefix)
#   --jobs, -j <N>                 Parallel make jobs
#
# Output:
#   third_party/ffmpeg-ohos/<abi>/
#     include/
#     lib/lib{avformat,avcodec,swresample,avutil}.a
#     lib/cmake/FFMPEG/FFMPEGConfig.cmake

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../../.." && pwd)"

FFMPEG_VERSION="7.1.1"
ABIS="arm64-v8a"
OHOS_NDK="${OHOS_NDK_HOME:-${OHOS_SDK_NATIVE:-}}"
DEPS_PREFIX=""
WITH_DAV1D=0
WITH_VPX=0
WITH_WEBP=0
WITH_OPUS=0
JOBS="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 8)"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --abi)
      ABIS="$2"
      shift 2
      ;;
    --version)
      FFMPEG_VERSION="$2"
      shift 2
      ;;
    --ndk)
      OHOS_NDK="$2"
      shift 2
      ;;
    --deps-prefix)
      DEPS_PREFIX="$2"
      shift 2
      ;;
    --with-dav1d)
      WITH_DAV1D=1
      shift
      ;;
    --with-vpx)
      WITH_VPX=1
      shift
      ;;
    --with-webp)
      WITH_WEBP=1
      shift
      ;;
    --with-opus)
      WITH_OPUS=1
      shift
      ;;
    --jobs|-j)
      JOBS="$2"
      shift 2
      ;;
    -h|--help)
      sed -n '5,27p' "$0"
      exit 0
      ;;
    *)
      echo "[ffmpeg-ohos] Unknown argument: $1" >&2
      exit 2
      ;;
  esac
done

detect_ohos_ndk() {
  if [[ -n "${OHOS_NDK}" && -d "${OHOS_NDK}/llvm/bin" && -d "${OHOS_NDK}/sysroot" ]]; then
    echo "${OHOS_NDK}"
    return 0
  fi

  local candidates=()
  if [[ -n "${DEVECO_SDK_HOME:-}" ]]; then
    candidates+=(
      "${DEVECO_SDK_HOME}/default/openharmony/native"
      "${DEVECO_SDK_HOME}/default/hms/native"
    )
  fi
  candidates+=(
    "${HOME}/Library/Huawei/Sdk/openharmony/12/native"
    "${HOME}/Library/OpenHarmony/Sdk/12/native"
    "${HOME}/Huawei/Sdk/openharmony/12/native"
    "/Applications/DevEco-Studio.app/Contents/sdk/default/openharmony/native"
    "/opt/ohos-sdk/linux/native"
  )

  for c in "${candidates[@]}"; do
    if [[ -d "${c}/llvm/bin" && -d "${c}/sysroot" ]]; then
      echo "${c}"
      return 0
    fi
  done

  echo "[ffmpeg-ohos] Error: HarmonyOS NDK (native/) not found." >&2
  echo "[ffmpeg-ohos] Set OHOS_NDK_HOME or pass --ndk /path/to/openharmony/native" >&2
  exit 1
}

OHOS_NDK="$(detect_ohos_ndk)"
LLVM_BIN="${OHOS_NDK}/llvm/bin"
SYSROOT="${OHOS_NDK}/sysroot"

echo "[ffmpeg-ohos] Using OHOS NDK: ${OHOS_NDK}, FFmpeg=${FFMPEG_VERSION}"

OUT_ROOT="${REPO_ROOT}/third_party/ffmpeg-ohos"
WORK_ROOT="${REPO_ROOT}/build/ohos-deps"
DL_DIR="${WORK_ROOT}/downloads"
SRC_DIR="${WORK_ROOT}/src/ffmpeg-${FFMPEG_VERSION}"
TARBALL_NAME="ffmpeg-${FFMPEG_VERSION}.tar.xz"
TARBALL="${DL_DIR}/${TARBALL_NAME}"
URL="https://ffmpeg.org/releases/${TARBALL_NAME}"

mkdir -p "${OUT_ROOT}" "${DL_DIR}" "${WORK_ROOT}/src"

find_cached_tarball() {
  local candidates=(
    "${TARBALL}"
    "${REPO_ROOT}/third_party/${TARBALL_NAME}"
    "${REPO_ROOT}/third_party/downloads/${TARBALL_NAME}"
    "${REPO_ROOT}/build/android-deps/downloads/${TARBALL_NAME}"
    "${REPO_ROOT}/build/ios-deps/downloads/${TARBALL_NAME}"
  )
  for c in "${candidates[@]}"; do
    if [[ -f "${c}" ]]; then
      echo "${c}"
      return 0
    fi
  done
  return 1
}

CACHED_TARBALL="$(find_cached_tarball || true)"
if [[ -n "${CACHED_TARBALL}" ]]; then
  echo "[ffmpeg-ohos] Reusing cached tarball: ${CACHED_TARBALL}"
  TARBALL="${CACHED_TARBALL}"
else
  echo "[ffmpeg-ohos] Downloading ${URL} ..."
  curl -fL --retry 3 --retry-delay 2 -o "${TARBALL}.part" "${URL}"
  mv "${TARBALL}.part" "${TARBALL}"
fi

if [[ ! -d "${SRC_DIR}" ]]; then
  echo "[ffmpeg-ohos] Extracting ${TARBALL} -> ${WORK_ROOT}/src ..."
  tar -xf "${TARBALL}" -C "${WORK_ROOT}/src"
fi

write_cmake_config() {
  local prefix="$1"
  local extra_link_libs="$2"
  local cmake_dir="${prefix}/lib/cmake/FFMPEG"
  mkdir -p "${cmake_dir}"
  cat > "${cmake_dir}/FFMPEGConfig.cmake" <<EOF
# Generated by proj/OHOS/scripts/build_ffmpeg_ohos.sh for YACut HarmonyOS cross-builds.
get_filename_component(_yacut_ffmpeg_prefix "\${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)

set(FFMPEG_INCLUDE_DIRS "\${_yacut_ffmpeg_prefix}/include")
set(FFMPEG_VERSION "${FFMPEG_VERSION}")
set(FFMPEG_FOUND TRUE)

set(_yacut_ffmpeg_libs
  "\${_yacut_ffmpeg_prefix}/lib/libavformat.a"
  "\${_yacut_ffmpeg_prefix}/lib/libavcodec.a"
  "\${_yacut_ffmpeg_prefix}/lib/libswresample.a"
  "\${_yacut_ffmpeg_prefix}/lib/libavutil.a"
)
set(FFMPEG_LIBRARIES \${_yacut_ffmpeg_libs})

if(NOT TARGET FFMPEG::FFMPEG)
  add_library(FFMPEG::FFMPEG INTERFACE IMPORTED)
  set_target_properties(FFMPEG::FFMPEG PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "\${FFMPEG_INCLUDE_DIRS}"
    INTERFACE_LINK_LIBRARIES "\${_yacut_ffmpeg_libs};z;m${extra_link_libs}"
  )
endif()
EOF
}

build_abi() {
  local abi="$1"
  local arch=""
  local target_triple=""
  local extra_configure_args=()
  local extra_cmake_libs=""

  case "${abi}" in
    arm64-v8a)
      arch="aarch64"
      target_triple="aarch64-linux-ohos"
      extra_configure_args+=(--enable-neon)
      ;;
    x86_64)
      arch="x86_64"
      target_triple="x86_64-linux-ohos"
      extra_configure_args+=(--disable-x86asm)
      ;;
    *)
      echo "[ffmpeg-ohos] Unsupported ABI: ${abi} (supported: arm64-v8a, x86_64)" >&2
      exit 2
      ;;
  esac

  local prefix="${OUT_ROOT}/${abi}"
  if [[ -f "${prefix}/lib/libavformat.a" && -f "${prefix}/lib/libavcodec.a" && \
        -f "${prefix}/lib/libavutil.a" && -f "${prefix}/lib/libswresample.a" && \
        -f "${prefix}/lib/cmake/FFMPEG/FFMPEGConfig.cmake" ]]; then
    echo "[ffmpeg-ohos] ABI ${abi} already built at ${prefix}, skipping."
    return 0
  fi

  local cc="${LLVM_BIN}/clang"
  local cxx="${LLVM_BIN}/clang++"
  local ar="${LLVM_BIN}/llvm-ar"
  local nm="${LLVM_BIN}/llvm-nm"
  local ranlib="${LLVM_BIN}/llvm-ranlib"
  local strip_bin="${LLVM_BIN}/llvm-strip"

  if [[ ! -x "${cc}" ]]; then
    echo "[ffmpeg-ohos] Error: clang not found at ${cc}" >&2
    exit 1
  fi

  local cflags="--target=${target_triple} --sysroot=${SYSROOT} -D__MUSL__ -D__OHOS__ -fPIC -O2 -Wno-deprecated-declarations"
  local ldflags="--target=${target_triple} --sysroot=${SYSROOT} -fuse-ld=lld"

  if [[ -n "${DEPS_PREFIX}" ]]; then
    local abi_deps="${DEPS_PREFIX}/${abi}"
    if [[ ! -d "${abi_deps}" ]]; then
      abi_deps="${DEPS_PREFIX}"
    fi
    export PKG_CONFIG_LIBDIR="${abi_deps}/lib/pkgconfig"
    cflags="${cflags} -I${abi_deps}/include"
    ldflags="${ldflags} -L${abi_deps}/lib"
  fi

  if [[ "${WITH_DAV1D}" -eq 1 ]]; then
    extra_configure_args+=(--enable-libdav1d)
    extra_cmake_libs="${extra_cmake_libs};dav1d"
  fi
  if [[ "${WITH_VPX}" -eq 1 ]]; then
    extra_configure_args+=(--enable-libvpx)
    extra_cmake_libs="${extra_cmake_libs};vpx"
  fi
  if [[ "${WITH_WEBP}" -eq 1 ]]; then
    extra_configure_args+=(--enable-libwebp)
    extra_cmake_libs="${extra_cmake_libs};webp;webpmux"
  fi
  if [[ "${WITH_OPUS}" -eq 1 ]]; then
    extra_configure_args+=(--enable-libopus)
    extra_cmake_libs="${extra_cmake_libs};opus"
  fi

  local work_dir="${WORK_ROOT}/work/ffmpeg-${abi}"
  rm -rf "${work_dir}"
  mkdir -p "${work_dir}"

  echo "[ffmpeg-ohos] Configuring ${abi} (target=${target_triple}) ..."
  (
    cd "${work_dir}"
    "${SRC_DIR}/configure" \
      --prefix="${prefix}" \
      --enable-cross-compile \
      --target-os=linux \
      --arch="${arch}" \
      --cc="${cc}" \
      --cxx="${cxx}" \
      --ar="${ar}" \
      --nm="${nm}" \
      --ranlib="${ranlib}" \
      --strip="${strip_bin}" \
      --sysroot="${SYSROOT}" \
      --extra-cflags="${cflags}" \
      --extra-ldflags="${ldflags}" \
      --enable-static \
      --disable-shared \
      --enable-pic \
      --disable-symver \
      --disable-gpl \
      --disable-nonfree \
      --disable-programs \
      --disable-doc \
      --disable-debug \
      --disable-avdevice \
      --disable-avfilter \
      --disable-swscale \
      --disable-postproc \
      --disable-network \
      --disable-autodetect \
      --enable-zlib \
      --disable-bzlib \
      --disable-iconv \
      --disable-vulkan \
      --disable-sdl2 \
      --disable-xlib \
      --disable-libxcb \
      "${extra_configure_args[@]}"

    echo "[ffmpeg-ohos] Building ${abi} with -j${JOBS} ..."
    make -j"${JOBS}"
    make install
  )

  write_cmake_config "${prefix}" "${extra_cmake_libs}"
  echo "[ffmpeg-ohos] Installed ${abi} -> ${prefix}"
}

case "${ABIS}" in
  all)
    build_abi "arm64-v8a"
    build_abi "x86_64"
    ;;
  arm64-v8a|x86_64)
    build_abi "${ABIS}"
    ;;
  *)
    echo "[ffmpeg-ohos] Invalid --abi: ${ABIS} (supported: arm64-v8a | x86_64 | all)" >&2
    exit 2
    ;;
esac
