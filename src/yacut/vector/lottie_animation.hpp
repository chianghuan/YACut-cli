// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Pimpl 封装的 Lottie 矢量动画实例（底层基于 Skia Skottie，零 Skia 头文件暴露）。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

#include "yacut/core/error.hpp"
#include "yacut/export.hpp"

namespace yacut::vector {

class VectorScene;

class YACUT_API LottieAnimation {
 public:
  LottieAnimation();
  ~LottieAnimation();

  LottieAnimation(const LottieAnimation&) = delete;
  LottieAnimation& operator=(const LottieAnimation&) = delete;
  LottieAnimation(LottieAnimation&&) noexcept;
  LottieAnimation& operator=(LottieAnimation&&) noexcept;

  static core::Expected<LottieAnimation> parse(std::string_view json_bytes,
                                               std::string_view resource_dir = {});
  static core::Expected<LottieAnimation> load_file(std::string_view path);

  bool valid() const noexcept;
  float width() const noexcept;
  float height() const noexcept;
  double fps() const noexcept;
  double duration_sec() const noexcept;
  double in_point() const noexcept;
  double out_point() const noexcept;
  float total_frames() const noexcept;

  // 按相对帧号（0.0 = 首帧）执行 CPU 光栅化，输出直通 Alpha（AlphaMode::straight）BGRA8。
  bool render_frame_bgra8_straight(double frame_index, std::uint8_t* dst,
                                   std::uint32_t dst_width, std::uint32_t dst_height,
                                   std::size_t dst_stride);

  // 将指定帧录制为不可变 VectorScene（底层为 SkPicture），供 GPU IVectorRenderer 零拷贝回放。
  VectorScene record_frame_scene(double frame_index);

 private:
  struct Impl;
  explicit LottieAnimation(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::vector
