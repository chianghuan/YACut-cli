// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/hal/renderer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace yacut::hal {
namespace {

void copy_or_swap_rows(const std::uint8_t* src, std::size_t row_bytes, std::uint8_t* dst,
                       std::size_t dst_stride, std::uint32_t width, std::uint32_t height,
                       bool swap_rb) noexcept {
  if (!swap_rb) {
    if (dst_stride == row_bytes) {
      std::memcpy(dst, src, row_bytes * height);
      return;
    }
    for (std::uint32_t y = 0; y < height; ++y) {
      std::memcpy(dst + static_cast<std::size_t>(y) * dst_stride,
                  src + static_cast<std::size_t>(y) * row_bytes, row_bytes);
    }
    return;
  }
  for (std::uint32_t y = 0; y < height; ++y) {
    const std::uint8_t* srow = src + static_cast<std::size_t>(y) * row_bytes;
    std::uint8_t* drow = dst + static_cast<std::size_t>(y) * dst_stride;
    for (std::uint32_t x = 0; x < width; ++x) {
      const std::size_t o = static_cast<std::size_t>(x) * 4U;
      drow[o + 0] = srow[o + 2];
      drow[o + 1] = srow[o + 1];
      drow[o + 2] = srow[o + 0];
      drow[o + 3] = srow[o + 3];
    }
  }
}

struct SdrTransferLuts {
  std::array<float, 256> srgb_to_lin{};
  std::array<float, 256> bt709_to_lin{};
  std::array<std::uint8_t, 4096> lin_to_srgb{};
  std::array<std::uint8_t, 4096> lin_to_bt709{};
};

const SdrTransferLuts& sdr_transfer_luts() noexcept {
  static const SdrTransferLuts kLuts = [] {
    SdrTransferLuts l{};
    for (std::size_t i = 0; i < 256; ++i) {
      const float v = static_cast<float>(i) * (1.0F / 255.0F);
      l.srgb_to_lin[i] = core::color_math::to_linear(v, core::color_math::kTransferSrgb);
      l.bt709_to_lin[i] = core::color_math::to_linear(v, core::color_math::kTransferBt709);
    }
    for (std::size_t i = 0; i < 4096; ++i) {
      const float lin = static_cast<float>(i) * (1.0F / 4095.0F);
      l.lin_to_srgb[i] = static_cast<std::uint8_t>(std::lround(
          std::clamp(core::color_math::from_linear(lin, core::color_math::kTransferSrgb), 0.0F, 1.0F) *
          255.0F));
      l.lin_to_bt709[i] = static_cast<std::uint8_t>(std::lround(
          std::clamp(core::color_math::from_linear(lin, core::color_math::kTransferBt709), 0.0F, 1.0F) *
          255.0F));
    }
    return l;
  }();
  return kLuts;
}

void blend_subtitle_rect_in_place(std::uint8_t* dst, std::size_t dst_stride, std::uint32_t target_w,
                                  std::uint32_t target_h, bool dst_is_bgra,
                                  const std::uint8_t* sub_pixels, std::uint32_t sub_src_w,
                                  std::uint32_t sub_src_h, std::size_t sub_src_stride,
                                  bool sub_is_rgba, std::int32_t sub_dx, std::int32_t sub_dy,
                                  std::uint32_t sub_dw, std::uint32_t sub_dh, std::uint32_t dst_tf,
                                  ColorPrimaries dst_prim, float sub_white,
                                  bool preserve_alpha) noexcept {
  if (sub_dw == 0U || sub_dh == 0U) return;
  const std::int32_t x0 = std::max<std::int32_t>(0, sub_dx);
  const std::int32_t y0 = std::max<std::int32_t>(0, sub_dy);
  const std::int32_t x1 = std::min<std::int32_t>(static_cast<std::int32_t>(target_w),
                                                sub_dx + static_cast<std::int32_t>(sub_dw));
  const std::int32_t y1 = std::min<std::int32_t>(static_cast<std::int32_t>(target_h),
                                                sub_dy + static_cast<std::int32_t>(sub_dh));
  if (x0 >= x1 || y0 >= y1) return;

  const bool fast_sdr_lut =
      (!preserve_alpha && dst_prim == ColorPrimaries::bt709 &&
       (dst_tf == core::color_math::kTransferSrgb || dst_tf == core::color_math::kTransferBt709));
  const auto& luts = sdr_transfer_luts();
  const auto& dst_to_lin =
      (dst_tf == core::color_math::kTransferSrgb) ? luts.srgb_to_lin : luts.bt709_to_lin;
  const auto& lin_to_dst =
      (dst_tf == core::color_math::kTransferSrgb) ? luts.lin_to_srgb : luts.lin_to_bt709;
  const bool dst_is_srgb = (dst_tf == core::color_math::kTransferSrgb);

  const std::size_t d_r = dst_is_bgra ? 2U : 0U;
  const std::size_t d_b = dst_is_bgra ? 0U : 2U;
  const std::size_t s_r = sub_is_rgba ? 0U : 2U;
  const std::size_t s_b = sub_is_rgba ? 2U : 0U;

  for (std::int32_t y = y0; y < y1; ++y) {
    const std::uint32_t sy = std::min<std::uint32_t>(
        static_cast<std::uint32_t>(
            (static_cast<std::uint64_t>(y - sub_dy) * sub_src_h) / sub_dh),
        sub_src_h - 1U);
    const std::uint8_t* sub_row = sub_pixels + static_cast<std::size_t>(sy) * sub_src_stride;
    std::uint8_t* dst_row = dst + static_cast<std::size_t>(y) * dst_stride;

    for (std::int32_t x = x0; x < x1; ++x) {
      const std::uint32_t sx = std::min<std::uint32_t>(
          static_cast<std::uint32_t>(
              (static_cast<std::uint64_t>(x - sub_dx) * sub_src_w) / sub_dw),
          sub_src_w - 1U);
      const std::uint8_t* sp = sub_row + static_cast<std::size_t>(sx) * 4U;
      const std::uint8_t sa_u8 = sp[3];
      if (sa_u8 == 0U) continue;
      std::uint8_t* dp = dst_row + static_cast<std::size_t>(x) * 4U;

      if (fast_sdr_lut) {
        if (sa_u8 == 255U) {
          if (dst_is_srgb) {
            dp[d_r] = sp[s_r];
            dp[1] = sp[1];
            dp[d_b] = sp[s_b];
          } else {
            dp[d_r] = lin_to_dst[static_cast<std::size_t>(luts.srgb_to_lin[sp[s_r]] * 4095.0F + 0.5F)];
            dp[1] = lin_to_dst[static_cast<std::size_t>(luts.srgb_to_lin[sp[1]] * 4095.0F + 0.5F)];
            dp[d_b] = lin_to_dst[static_cast<std::size_t>(luts.srgb_to_lin[sp[s_b]] * 4095.0F + 0.5F)];
          }
        } else {
          const float sa = static_cast<float>(sa_u8) * (1.0F / 255.0F);
          const float inv_a = 1.0F - sa;
          const float lr = luts.srgb_to_lin[sp[s_r]] * sa + dst_to_lin[dp[d_r]] * inv_a;
          const float lg = luts.srgb_to_lin[sp[1]] * sa + dst_to_lin[dp[1]] * inv_a;
          const float lb = luts.srgb_to_lin[sp[s_b]] * sa + dst_to_lin[dp[d_b]] * inv_a;
          dp[d_r] = lin_to_dst[static_cast<std::size_t>(std::clamp(lr, 0.0F, 1.0F) * 4095.0F + 0.5F)];
          dp[1] = lin_to_dst[static_cast<std::size_t>(std::clamp(lg, 0.0F, 1.0F) * 4095.0F + 0.5F)];
          dp[d_b] = lin_to_dst[static_cast<std::size_t>(std::clamp(lb, 0.0F, 1.0F) * 4095.0F + 0.5F)];
        }
        continue;
      }

      const float sa = static_cast<float>(sa_u8) * (1.0F / 255.0F);
      const std::array<float, 3> v_rgb = {
          static_cast<float>(dp[d_r]) * (1.0F / 255.0F),
          static_cast<float>(dp[1]) * (1.0F / 255.0F),
          static_cast<float>(dp[d_b]) * (1.0F / 255.0F),
      };
      const float va = static_cast<float>(dp[3]) * (1.0F / 255.0F);
      const std::array<float, 3> s_rgb = {
          static_cast<float>(sp[s_r]) * (1.0F / 255.0F),
          static_cast<float>(sp[1]) * (1.0F / 255.0F),
          static_cast<float>(sp[s_b]) * (1.0F / 255.0F),
      };
      const auto out = core::color_math::composite_subtitle_post_odt(
          v_rgb, va, s_rgb, sa, dst_tf, dst_prim, sub_white, preserve_alpha);
      dp[d_r] = static_cast<std::uint8_t>(std::lround(std::clamp(out[0], 0.0F, 1.0F) * 255.0F));
      dp[1] = static_cast<std::uint8_t>(std::lround(std::clamp(out[1], 0.0F, 1.0F) * 255.0F));
      dp[d_b] = static_cast<std::uint8_t>(std::lround(std::clamp(out[2], 0.0F, 1.0F) * 255.0F));
      if (preserve_alpha) {
        dp[3] = static_cast<std::uint8_t>(std::lround(std::clamp(out[3], 0.0F, 1.0F) * 255.0F));
      }
    }
  }
}

}  // namespace

void blend_subtitle_overlay_cpu(std::uint8_t* dst, std::uint32_t width, std::uint32_t height,
                                std::size_t stride, PixelFormat dst_format,
                                const SubtitleOverlayDesc& overlay, const ColorInfo& output_color,
                                bool preserve_alpha) noexcept {
  if (dst == nullptr || width == 0U || height == 0U || !overlay.valid()) return;
  if (dst_format != PixelFormat::bgra8 && dst_format != PixelFormat::rgba8) return;
  const std::uint8_t* sub_pixels = overlay.cpu_pixels;
  std::uint32_t sub_src_w = overlay.src_width;
  std::uint32_t sub_src_h = overlay.src_height;
  std::size_t sub_src_stride =
      overlay.src_stride == 0U ? (static_cast<std::size_t>(sub_src_w) * 4U) : overlay.src_stride;
  bool sub_is_rgba = (overlay.format == PixelFormat::rgba8);
  if (overlay.texture.valid()) {
    const auto* stex = overlay.texture.as<GpuTexture>();
    if (stex == nullptr || stex->kind != TextureKind::cpu_buffer ||
        stex->native_texture == nullptr) {
      return;
    }
    sub_pixels = static_cast<const std::uint8_t*>(stex->native_texture);
    sub_src_w = stex->width;
    sub_src_h = stex->height;
    sub_src_stride = static_cast<std::size_t>(sub_src_w) * 4U;
    sub_is_rgba = (stex->format == PixelFormat::rgba8);
  }
  if (sub_pixels == nullptr || sub_src_w == 0U || sub_src_h == 0U) return;

  const std::size_t dst_stride = stride == 0U ? (static_cast<std::size_t>(width) * 4U) : stride;
  const std::uint32_t dst_tf = core::color_math::transfer_code(
      output_color.transfer == TransferFunction::unspecified ? TransferFunction::srgb
                                                             : output_color.transfer);
  const ColorPrimaries dst_prim = core::color_math::effective_primaries(output_color.primaries);
  blend_subtitle_rect_in_place(dst, dst_stride, width, height, dst_format == PixelFormat::bgra8,
                               sub_pixels, sub_src_w, sub_src_h, sub_src_stride, sub_is_rgba,
                               overlay.dst_x, overlay.dst_y, overlay.effective_dst_width(),
                               overlay.effective_dst_height(), dst_tf, dst_prim,
                               overlay.reference_white_nits, preserve_alpha);
}

core::Status readback_cpu_texture(const GpuTexture& tex, const ReadbackTarget& target) noexcept {
  if (target.data == nullptr || target.width == 0 || target.height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  if (target.format != PixelFormat::bgra8 && target.format != PixelFormat::rgba8) {
    return core::ErrorCode::unsupported_format;
  }
  if (tex.native_texture == nullptr || tex.width != target.width || tex.height != target.height) {
    return core::ErrorCode::invalid_argument;
  }
  if (tex.kind != TextureKind::cpu_buffer ||
      (tex.format != PixelFormat::bgra8 && tex.format != PixelFormat::rgba8)) {
    return core::ErrorCode::unsupported_format;
  }

  const std::size_t row_bytes = static_cast<std::size_t>(target.width) * 4U;
  const std::size_t dst_stride = target.stride == 0 ? row_bytes : target.stride;
  if (dst_stride < row_bytes) {
    return core::ErrorCode::invalid_argument;
  }

  const auto* src = static_cast<const std::uint8_t*>(tex.native_texture);
  const bool swap_rb = (tex.format != target.format);
  const bool apply_lut = (target.color_lut != nullptr && target.color_lut->valid());

  const SubtitleOverlayDesc* sub =
      (target.subtitle_overlay != nullptr && target.subtitle_overlay->valid())
          ? target.subtitle_overlay
          : nullptr;
  const std::uint8_t* sub_pixels = nullptr;
  std::uint32_t sub_src_w = 0;
  std::uint32_t sub_src_h = 0;
  std::size_t sub_src_stride = 0;
  bool sub_is_rgba = true;
  if (sub != nullptr) {
    if (sub->texture.valid()) {
      const auto* stex = sub->texture.as<GpuTexture>();
      if (stex != nullptr && stex->kind == TextureKind::cpu_buffer &&
          stex->native_texture != nullptr) {
        sub_pixels = static_cast<const std::uint8_t*>(stex->native_texture);
        sub_src_w = stex->width;
        sub_src_h = stex->height;
        sub_src_stride = static_cast<std::size_t>(sub_src_w) * 4U;
        sub_is_rgba = (stex->format == PixelFormat::rgba8);
      }
    } else if (sub->cpu_pixels != nullptr) {
      sub_pixels = sub->cpu_pixels;
      sub_src_w = sub->src_width;
      sub_src_h = sub->src_height;
      sub_src_stride =
          sub->src_stride == 0 ? (static_cast<std::size_t>(sub_src_w) * 4U) : sub->src_stride;
      sub_is_rgba = (sub->format == PixelFormat::rgba8);
    }
  }
  const bool apply_sub = (sub_pixels != nullptr && sub_src_w > 0 && sub_src_h > 0);
  const bool src_is_rgba = (tex.format == PixelFormat::rgba8);
  const bool dst_is_bgra = (target.format == PixelFormat::bgra8);
  const std::uint32_t dst_tf = core::color_math::transfer_code(
      target.output_color.transfer == TransferFunction::unspecified ? TransferFunction::srgb
                                                                    : target.output_color.transfer);
  const ColorPrimaries dst_prim =
      core::color_math::effective_primaries(target.output_color.primaries);
  const std::int32_t sub_dx = apply_sub ? sub->dst_x : 0;
  const std::int32_t sub_dy = apply_sub ? sub->dst_y : 0;
  const std::uint32_t sub_dw = apply_sub ? sub->effective_dst_width() : 0U;
  const std::uint32_t sub_dh = apply_sub ? sub->effective_dst_height() : 0U;
  const float sub_white =
      apply_sub ? sub->reference_white_nits : core::color_math::kSdrReferenceWhiteNits;

  if (!apply_lut) {
    copy_or_swap_rows(src, row_bytes, target.data, dst_stride, target.width, target.height,
                      swap_rb);
    if (apply_sub) {
      blend_subtitle_rect_in_place(target.data, dst_stride, target.width, target.height,
                                   dst_is_bgra, sub_pixels, sub_src_w, sub_src_h, sub_src_stride,
                                   sub_is_rgba, sub_dx, sub_dy, sub_dw, sub_dh, dst_tf, dst_prim,
                                   sub_white, target.unpremultiply_alpha);
    }
    return {};
  }

  for (std::uint32_t y = 0; y < target.height; ++y) {
    const std::uint8_t* src_row = src + static_cast<std::size_t>(y) * row_bytes;
    std::uint8_t* dst_row = target.data + static_cast<std::size_t>(y) * dst_stride;
    for (std::uint32_t x = 0; x < target.width; ++x) {
      const float r0 = static_cast<float>(src_row[x * 4U + (src_is_rgba ? 0U : 2U)]) / 255.0F;
      const float g0 = static_cast<float>(src_row[x * 4U + 1U]) / 255.0F;
      const float b0 = static_cast<float>(src_row[x * 4U + (src_is_rgba ? 2U : 0U)]) / 255.0F;
      const auto mapped = target.color_lut->evaluate(r0, g0, b0);
      const auto ru =
          static_cast<std::uint8_t>(std::lround(std::clamp(mapped[0], 0.0F, 1.0F) * 255.0F));
      const auto gu =
          static_cast<std::uint8_t>(std::lround(std::clamp(mapped[1], 0.0F, 1.0F) * 255.0F));
      const auto bu =
          static_cast<std::uint8_t>(std::lround(std::clamp(mapped[2], 0.0F, 1.0F) * 255.0F));
      dst_row[x * 4U + 0] = dst_is_bgra ? bu : ru;
      dst_row[x * 4U + 1] = gu;
      dst_row[x * 4U + 2] = dst_is_bgra ? ru : bu;
      dst_row[x * 4U + 3] = src_row[x * 4U + 3U];
    }
  }
  if (apply_sub) {
    blend_subtitle_rect_in_place(target.data, dst_stride, target.width, target.height, dst_is_bgra,
                                 sub_pixels, sub_src_w, sub_src_h, sub_src_stride, sub_is_rgba,
                                 sub_dx, sub_dy, sub_dw, sub_dh, dst_tf, dst_prim, sub_white,
                                 target.unpremultiply_alpha);
  }
  return {};
}

}  // namespace yacut::hal
