// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/grab_common.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

namespace yacut::editor::detail {

std::string format_batch_image_path(std::string_view output_dir, std::string_view prefix,
                                    std::size_t index, std::string_view ext) {
  char num_buf[32];
  std::snprintf(num_buf, sizeof(num_buf), "%04zu", index);
  std::string file_path(output_dir);
  if (!file_path.empty() && file_path.back() != '/' && file_path.back() != '\\') {
    file_path.push_back('/');
  }
  file_path += prefix;
  file_path += num_buf;
  file_path += ext;
  return file_path;
}

hal::ImageEncodeOptions make_image_encode_options(
    hal::ImageEncodeFormat format, int jpeg_quality, int webp_quality, bool webp_lossless,
    std::optional<hal::ColorInfo> color) noexcept {
  hal::ImageEncodeOptions enc_opts;
  enc_opts.format = format;
  enc_opts.jpeg_quality = jpeg_quality;
  enc_opts.webp_quality = webp_quality;
  enc_opts.webp_lossless = webp_lossless;
  if (color.has_value()) {
    enc_opts.color = *color;
  }
  return enc_opts;
}

hal::ImageInput make_image_input(const GrabbedFrame& frame) noexcept {
  hal::ImageInput input;
  input.data = frame.pixels.data();
  input.width = frame.width;
  input.height = frame.height;
  input.stride = frame.stride;
  input.format = frame.format;
  return input;
}

core::Status readback_or_copy_bgra_frame(
    hal::IGpuContext& gpu_ctx, const core::FrameRef& frame, std::uint32_t src_w,
    std::uint32_t src_h, GrabSize target_size, core::FillMode fill_mode, GrabbedFrame& out,
    std::vector<std::uint8_t>& readback_scratch,
    std::shared_ptr<const core::BakedColorLut3D> color_lut) {
  out.width = target_size.width;
  out.height = target_size.height;
  out.stride = target_size.width * 4U;
  out.format = hal::PixelFormat::bgra8;
  out.pixels.resize(static_cast<std::size_t>(out.stride) * out.height);

  const hal::ColorInfo srgb_out{hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
                                hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                hal::BitDepth::bit8, hal::AlphaMode::premultiplied};

  if (src_w == target_size.width && src_h == target_size.height) {
    const hal::ReadbackTarget rb{out.pixels.data(), out.stride, src_w, src_h,
                                 hal::PixelFormat::bgra8, nullptr, 0, srgb_out,
                                 std::move(color_lut)};
    return gpu_ctx.readback(frame, rb);
  }

  readback_scratch.resize(static_cast<std::size_t>(src_w) * src_h * 4U);
  const hal::ReadbackTarget rb{readback_scratch.data(), 0, src_w, src_h, hal::PixelFormat::bgra8,
                               nullptr, 0, srgb_out, std::move(color_lut)};
  if (const core::Status st = gpu_ctx.readback(frame, rb); !st.ok()) {
    return st;
  }
  resample_bgra_frame(readback_scratch.data(), src_w, src_h, out.pixels.data(), target_size.width,
                      target_size.height, fill_mode);
  return {};
}

core::Status dispatch_batch_group_items(const std::vector<GrabRequestSlot>& requests,
                                        GrabbedFrame frame, GrabBatchSignal& signal,
                                        const GrabBatchItemCallback& on_item,
                                        std::size_t& completed_items) {
  const std::size_t count = requests.size();
  for (std::size_t i = 0; i < count; ++i) {
    {
      std::lock_guard<std::mutex> lock(signal.mutex);
      if (signal.cancel_requested) {
        return core::ErrorCode::cancelled;
      }
    }
    const GrabRequestSlot& slot = requests[i];
    GrabBatchItem item;
    item.request_index = slot.request_index;
    item.requested_pts = slot.requested_pts;
    if (i + 1U == count) {
      // NOLINTNEXTLINE(bugprone-use-after-move) — executed only on final iteration
      frame.expect_pts = slot.requested_pts;
      item.frame = std::move(frame);
    } else {
      GrabbedFrame copy = frame;
      copy.expect_pts = slot.requested_pts;
      item.frame = std::move(copy);
    }
    ++completed_items;
    if (on_item) {
      on_item(std::move(item));
    }
  }
  return {};
}

core::Expected<std::vector<std::chrono::nanoseconds>> resolve_contact_sheet_timestamps(
    const std::vector<std::chrono::nanoseconds>& requested, std::chrono::nanoseconds start,
    std::chrono::nanoseconds end, std::chrono::nanoseconds duration, std::uint32_t columns,
    std::uint32_t rows) {
  if (!requested.empty()) {
    return requested;
  }
  const std::chrono::nanoseconds range_start = std::max(std::chrono::nanoseconds::zero(), start);
  const std::chrono::nanoseconds range_end =
      end > std::chrono::nanoseconds::zero() ? std::min(end, duration) : duration;
  if (range_end <= range_start) {
    return core::ErrorCode::invalid_argument;
  }
  const std::size_t total_cells =
      static_cast<std::size_t>(columns) * static_cast<std::size_t>(rows);
  // 末格回退 1ms，避免落在半开区间 [start, end) 之外取到黑帧。
  const std::chrono::nanoseconds last_valid =
      range_end - range_start > std::chrono::milliseconds(1)
          ? (range_end - std::chrono::milliseconds(1))
          : range_start;

  std::vector<std::chrono::nanoseconds> sample_ts;
  sample_ts.reserve(total_cells);
  for (std::size_t i = 0; i < total_cells; ++i) {
    const double frac =
        total_cells > 1 ? static_cast<double>(i) / static_cast<double>(total_cells - 1) : 0.0;
    const auto offset_ns = static_cast<std::int64_t>(
        std::llround(static_cast<double>((last_valid - range_start).count()) * frac));
    sample_ts.push_back(range_start + std::chrono::nanoseconds(offset_ns));
  }
  return sample_ts;
}

core::Expected<ContactSheetCanvas> ContactSheetCanvas::create(const ContactSheetSpec& spec,
                                                              std::uint32_t source_width,
                                                              std::uint32_t source_height,
                                                              std::size_t item_count) {
  const GrabSize cell = resolve_grab_size(spec.cell_width, spec.cell_height, source_width,
                                          source_height, /*align_even=*/false);
  if (cell.width == 0 || cell.height == 0 || spec.columns == 0 || spec.rows == 0) {
    return core::ErrorCode::invalid_argument;
  }

  ContactSheetCanvas canvas;
  canvas.cell_size_ = cell;
  canvas.cols_ = spec.columns;
  canvas.pad_ = spec.padding;

  const std::uint32_t total_rows = std::max<std::uint32_t>(
      spec.rows, static_cast<std::uint32_t>((item_count + canvas.cols_ - 1U) / canvas.cols_));
  canvas.sheet_w_ = canvas.cols_ * cell.width + (canvas.cols_ + 1U) * canvas.pad_;
  canvas.sheet_h_ = total_rows * cell.height + (total_rows + 1U) * canvas.pad_;
  if (spec.format == hal::ImageEncodeFormat::yuv420p) {
    canvas.sheet_w_ = (canvas.sheet_w_ + 1U) & ~1U;
    canvas.sheet_h_ = (canvas.sheet_h_ + 1U) & ~1U;
  }

  canvas.pixels_.resize(static_cast<std::size_t>(canvas.sheet_w_) * canvas.sheet_h_ * 4U, 0);
  // 深灰底色区分每格边框（BGRA: 24, 24, 24, 255）
  auto* words = reinterpret_cast<std::uint32_t*>(canvas.pixels_.data());
  std::fill_n(words, static_cast<std::size_t>(canvas.sheet_w_) * canvas.sheet_h_, 0xFF181818U);
  return canvas;
}

void ContactSheetCanvas::blit_cells(const std::vector<GrabRequestSlot>& requests,
                                    const GrabbedFrame& frame, std::chrono::nanoseconds badge_pts,
                                    bool draw_timecode) noexcept {
  for (const GrabRequestSlot& slot : requests) {
    const std::size_t idx = slot.request_index;
    const auto col = static_cast<std::uint32_t>(idx % cols_);
    const auto row = static_cast<std::uint32_t>(idx / cols_);
    const std::uint32_t dst_x = pad_ + col * (cell_size_.width + pad_);
    const std::uint32_t dst_y = pad_ + row * (cell_size_.height + pad_);

    for (std::uint32_t y = 0; y < cell_size_.height; ++y) {
      std::memcpy(pixels_.data() + (static_cast<std::size_t>(dst_y + y) * sheet_w_ + dst_x) * 4U,
                  frame.pixels.data() + static_cast<std::size_t>(y) * frame.stride,
                  static_cast<std::size_t>(cell_size_.width) * 4U);
    }
    if (draw_timecode) {
      draw_timecode_badge(pixels_.data(), sheet_w_, sheet_h_, dst_x + 4U, dst_y + 4U,
                          cell_size_.width > 8U ? cell_size_.width - 8U : cell_size_.width,
                          cell_size_.height > 8U ? cell_size_.height - 8U : cell_size_.height,
                          format_short_timecode(badge_pts));
    }
  }
}

core::Status ContactSheetCanvas::save(
    const std::vector<std::unique_ptr<hal::IImageEncoder>>& encoders, std::string_view output_path,
    const ContactSheetSpec& spec) const {
  hal::ImageInput input;
  input.data = pixels_.data();
  input.width = sheet_w_;
  input.height = sheet_h_;
  input.stride = sheet_w_ * 4U;
  input.format = hal::PixelFormat::bgra8;

  const hal::ImageEncodeOptions enc_opts = make_image_encode_options(
      spec.format, spec.jpeg_quality, spec.webp_quality, spec.webp_lossless);
  return encode_image_to_file(encoders, input, output_path, enc_opts);
}

}  // namespace yacut::editor::detail
