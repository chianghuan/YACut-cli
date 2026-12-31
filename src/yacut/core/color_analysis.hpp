// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 感知空间色彩分析与镜头匹配核心算法（无 FFmpeg/GPU 依赖，纯 CPU 确定性实现）：
// - ACEScct 对数整形器（复用 color_math SSOT，保留 HDR > 1.0，严禁对线性光均匀分箱）；
// - Oklab 感知均匀色彩空间正/逆变换（解耦亮度 L 与色度 a, b）；
// - 自动曝光与白平衡分析（0.5% / 50% / 99.5% 对数亮度分位数 + 灰世界白平衡 -> levels.yafx 参数）；
// - 2-Pass 防闪烁时域平滑（切镜点检测断开 + 镜头内中值去离群与低通滤波 -> L1 关键帧数组）；
// - 色度抠像（Chroma Key）自动背景采样（YCbCr 色度聚类 -> chroma_key.yafx 参数）；
// - 跨镜头 Oklab 统计色彩匹配并导出标准 Adobe .cube 3D LUT（兼容 load_cube_lut_file）。

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/export.hpp"

namespace yacut::core {

// ---- Perceptual Shaper (ACEScct) & Oklab Conversions -----------------------

YACUT_API float acescct_encode(float lin) noexcept;
YACUT_API float acescct_decode(float log_v) noexcept;
YACUT_API std::array<float, 3> acescct_encode_rgb(const std::array<float, 3>& lin_rgb) noexcept;
YACUT_API std::array<float, 3> acescct_decode_rgb(const std::array<float, 3>& log_rgb) noexcept;

YACUT_API std::array<float, 3> linear_rec709_to_oklab(
    const std::array<float, 3>& linear_rgb) noexcept;
YACUT_API std::array<float, 3> oklab_to_linear_rec709(const std::array<float, 3>& lab) noexcept;

// ---- Non-owning BGRA8 Frame View -------------------------------------------

struct ColorFrameView {
  const std::uint8_t* bgra = nullptr;  // sRGB 编码 BGRA8 像素缓冲
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t stride = 0;  // 每行字节数（>= width * 4）
  std::int64_t timestamp_ms = 0;
};

// ---- Auto Exposure & White Balance (levels.yafx) ---------------------------

struct SuggestedLevels {
  float in_black = 0.0F;
  float in_white = 1.0F;
  float gamma = 1.0F;
  float out_black = 0.0F;
  float out_white = 1.0F;
  std::array<float, 3> wb_gain{1.0F, 1.0F, 1.0F};
};

struct FrameExposureMetrics {
  std::int64_t timestamp_ms = 0;
  float log_luma_p005 = 0.0F;     // ACEScct 0.5% 亮度分位数
  float log_luma_p50 = 0.0F;      // ACEScct 50% 亮度分位数
  float log_luma_p995 = 0.0F;     // ACEScct 99.5% 亮度分位数
  float linear_luma_p005 = 0.0F;  // 对应线性亮度
  float linear_luma_p50 = 0.0F;
  float linear_luma_p995 = 0.0F;
  float mean_log_luma = 0.0F;
  std::array<float, 3> wb_gain{1.0F, 1.0F, 1.0F};
  SuggestedLevels suggested_levels{};
  std::array<float, 64> luma_hist{};  // 64-bin 归一化 ACEScct 亮度直方图（切镜检测用）
};

struct ExposureAnalysisResult {
  float log_luma_p005 = 0.0F;
  float log_luma_p50 = 0.0F;
  float log_luma_p995 = 0.0F;
  float linear_luma_p005 = 0.0F;
  float linear_luma_p50 = 0.0F;
  float linear_luma_p995 = 0.0F;
  SuggestedLevels suggested_levels{};
  std::vector<FrameExposureMetrics> frames;
};

YACUT_API Expected<ExposureAnalysisResult> analyze_exposure_and_wb(
    std::span<const ColorFrameView> frames);

// ---- 2-Pass Anti-Flicker Temporal Smoothing (L1 Keyframes) -----------------

struct ScalarKeyframe {
  std::int64_t t = 0;  // 毫秒时间戳
  float v = 0.0F;
};

struct Vec3Keyframe {
  std::int64_t t = 0;  // 毫秒时间戳
  std::array<float, 3> v{1.0F, 1.0F, 1.0F};
};

struct LevelsKeyframes {
  std::vector<std::int64_t> scene_cuts_ms;
  std::vector<ScalarKeyframe> in_black;
  std::vector<ScalarKeyframe> in_white;
  std::vector<ScalarKeyframe> gamma;
  std::vector<Vec3Keyframe> wb_gain;
};

struct KeyframeSmoothingOptions {
  // 切镜点判定阈值（基于 64-bin ACEScct 直方图 L1 距离与均值亮度跳变，默认 0.35）。
  float cut_threshold = 0.35F;
  // 镜头内时域低通平滑半径（采样帧数，默认 2）。
  int smoothing_radius = 2;
};

YACUT_API LevelsKeyframes smooth_levels_keyframes(
    std::span<const FrameExposureMetrics> frames, const KeyframeSmoothingOptions& options = {});

// ---- Chroma Key Background Auto-Sampler (chroma_key.yafx) ------------------

struct SuggestedChromaKey {
  std::array<float, 3> key_color{0.0F, 1.0F, 0.0F};  // sRGB [0, 1]
  float similarity = 0.25F;
  float smoothness = 0.08F;
  float despill = 0.5F;
};

struct ChromaKeyAnalysisResult {
  SuggestedChromaKey suggested_chroma_key{};
  float confidence = 0.0F;      // [0, 1]
  float bg_chroma_std = 0.0F;   // 背景色度标准差（CbCr 平面）
  std::string detected_screen;  // "green" | "blue" | "custom"
};

YACUT_API Expected<ChromaKeyAnalysisResult> analyze_chroma_key(
    std::span<const ColorFrameView> frames);

// ---- Shot Match 3D LUT Fitting (.cube) -------------------------------------

struct OklabStats {
  std::array<float, 3> mean{0.0F, 0.0F, 0.0F};
  std::array<float, 3> stddev{0.0F, 0.0F, 0.0F};
};

struct ShotMatchOptions {
  std::uint32_t lut_size = 33U;  // 17 或 33（默认 33）
  float strength = 1.0F;         // 混合强度 [0, 1]
  std::string title = "YACut Shot Match";
};

struct ShotMatchResult {
  std::string cube_text;
  OklabStats src_stats{};
  OklabStats ref_stats{};
  std::uint32_t lut_size = 33U;
  float strength = 1.0F;
};

YACUT_API Expected<ShotMatchResult> fit_shot_match_cube_lut(
    std::span<const ColorFrameView> src_frames, std::span<const ColorFrameView> ref_frames,
    const ShotMatchOptions& options = {});

YACUT_API Status write_cube_lut_file(std::string_view output_path, std::string_view cube_text);

}  // namespace yacut::core
