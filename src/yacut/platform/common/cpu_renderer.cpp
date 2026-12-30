// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/common/cpu_renderer.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#include "yacut/core/platform_profile.hpp"
#include "yacut/core/simd/pixel_kernels.hpp"

namespace yacut::platform::common {
namespace {

struct DesktopTexture : hal::GpuTexture {
  std::vector<std::uint8_t> pixels;
  core::FrameRef owner;
};

core::BufferTraits texture_traits(const hal::TextureDescriptor& descriptor) {
  core::BufferTraits traits;
  traits.create = [descriptor]() -> void* {
    auto* storage = new DesktopTexture{};
    storage->pixels.resize(static_cast<std::size_t>(descriptor.width) * descriptor.height * 4, 0);
    storage->native_texture = storage->pixels.data();
    storage->completion_fence = 0;
    storage->width = descriptor.width;
    storage->height = descriptor.height;
    storage->format = descriptor.format;
    storage->kind = descriptor.kind;
    return hal::to_texture_payload(storage);
  };
  traits.destroy = [](void* payload) { delete hal::texture_storage_cast<DesktopTexture>(payload); };
  traits.payload_size = 0;
  return traits;
}

core::BufferTraits imported_texture_traits() {
  core::BufferTraits traits;
  traits.create = []() -> void* { return hal::to_texture_payload(new DesktopTexture{}); };
  traits.destroy = [](void* payload) { delete hal::texture_storage_cast<DesktopTexture>(payload); };
  traits.reset = [](void* payload) {
    auto* storage = hal::texture_storage_cast<DesktopTexture>(payload);
    storage->native_texture = nullptr;
    storage->owner.reset();
  };
  traits.payload_size = 0;
  return traits;
}

constexpr std::array<hal::PixelFormat, 2> kOutputFormats{
    hal::PixelFormat::bgra8, hal::PixelFormat::rgba8};
constexpr std::array<hal::TransferFunction, 2> kTransferFunctions{
    hal::TransferFunction::sdr, hal::TransferFunction::srgb};
constexpr std::uint32_t kMaxTextureSize = 8192;
constexpr std::uint32_t kMaxLayerCount =
    core::memory_profile() == core::MemoryProfile::desktop ? 1024U : 64U;

template <typename T, std::size_t N>
bool contains(const std::array<T, N>& values, T value) noexcept {
  return std::find(values.begin(), values.end(), value) != values.end();
}

inline std::uint32_t swap_rb_u32(std::uint32_t px) noexcept {
  return (px & 0xFF00FF00U) | ((px & 0x000000FFU) << 16U) | ((px & 0x00FF0000U) >> 16U);
}

inline std::uint8_t clamp_u8(int v) noexcept {
  return static_cast<std::uint8_t>(std::clamp(v, 0, 255));
}

// 读取单像素并转为 Premultiplied BGRA（若源为 straight alpha 则预乘，确保双线性采样无黑边）。
inline void fetch_premult_bgra(const std::uint8_t* px, bool src_is_rgba, bool src_is_straight,
                               float out[4]) noexcept {
  const float b = static_cast<float>(src_is_rgba ? px[2] : px[0]);
  const float g = static_cast<float>(px[1]);
  const float r = static_cast<float>(src_is_rgba ? px[0] : px[2]);
  const float a = static_cast<float>(px[3]);
  if (src_is_straight && px[3] < 255U) {
    const float af = a * (1.0F / 255.0F);
    out[0] = b * af;
    out[1] = g * af;
    out[2] = r * af;
    out[3] = a;
  } else {
    out[0] = b;
    out[1] = g;
    out[2] = r;
    out[3] = a;
  }
}

inline float blend_overlay_ch(float b, float s) noexcept {
  return (b <= 0.5F) ? (2.0F * b * s) : (1.0F - 2.0F * (1.0F - b) * (1.0F - s));
}

inline float blend_soft_light_ch(float b, float s) noexcept {
  if (s <= 0.5F) {
    return b - (1.0F - 2.0F * s) * b * (1.0F - b);
  }
  const float d = (b <= 0.25F) ? (((16.0F * b - 12.0F) * b + 4.0F) * b) : std::sqrt(b);
  return b + (2.0F * s - 1.0F) * (d - b);
}

inline void blend_premult_pixel_bgra(std::uint8_t* dst, const float src_p[4],
                                     hal::BlendMode mode) noexcept {
  const float sa = std::clamp(src_p[3] * (1.0F / 255.0F), 0.0F, 1.0F);
  const float inv_sa = 1.0F - sa;
  if (mode == hal::BlendMode::source_over) {
    if (src_p[3] >= 254.5F) {
      dst[0] = clamp_u8(static_cast<int>(std::lround(src_p[0])));
      dst[1] = clamp_u8(static_cast<int>(std::lround(src_p[1])));
      dst[2] = clamp_u8(static_cast<int>(std::lround(src_p[2])));
      dst[3] = 255U;
      return;
    }
    dst[0] = clamp_u8(static_cast<int>(std::lround(src_p[0] + static_cast<float>(dst[0]) * inv_sa)));
    dst[1] = clamp_u8(static_cast<int>(std::lround(src_p[1] + static_cast<float>(dst[1]) * inv_sa)));
    dst[2] = clamp_u8(static_cast<int>(std::lround(src_p[2] + static_cast<float>(dst[2]) * inv_sa)));
    dst[3] = clamp_u8(static_cast<int>(std::lround(src_p[3] + static_cast<float>(dst[3]) * inv_sa)));
  } else if (mode == hal::BlendMode::add) {
    dst[0] = clamp_u8(static_cast<int>(std::lround(src_p[0] + static_cast<float>(dst[0]))));
    dst[1] = clamp_u8(static_cast<int>(std::lround(src_p[1] + static_cast<float>(dst[1]))));
    dst[2] = clamp_u8(static_cast<int>(std::lround(src_p[2] + static_cast<float>(dst[2]))));
    dst[3] = clamp_u8(static_cast<int>(std::lround(src_p[3] + static_cast<float>(dst[3]) * inv_sa)));
  } else if (mode == hal::BlendMode::multiply) {
    // multiply: dst.rgb * (src_p.rgb / 255 + (1 - sa))
    const float fb = src_p[0] * (1.0F / 255.0F) + inv_sa;
    const float fg = src_p[1] * (1.0F / 255.0F) + inv_sa;
    const float fr = src_p[2] * (1.0F / 255.0F) + inv_sa;
    dst[0] = clamp_u8(static_cast<int>(std::lround(static_cast<float>(dst[0]) * fb)));
    dst[1] = clamp_u8(static_cast<int>(std::lround(static_cast<float>(dst[1]) * fg)));
    dst[2] = clamp_u8(static_cast<int>(std::lround(static_cast<float>(dst[2]) * fr)));
  } else if (mode == hal::BlendMode::screen) {
    // Premultiplied Alpha screen: C_o = C_s * (1 - C_d) + C_d, A_o = A_s + A_d * (1 - A_s)
    for (int c = 0; c < 3; ++c) {
      const float dc = static_cast<float>(dst[c]);
      const float out_c = src_p[c] * (1.0F - dc * (1.0F / 255.0F)) + dc;
      dst[c] = clamp_u8(static_cast<int>(std::lround(out_c)));
    }
    dst[3] = clamp_u8(static_cast<int>(std::lround(src_p[3] + static_cast<float>(dst[3]) * inv_sa)));
  } else {
    // overlay / soft_light (W3C Premultiplied Alpha compositing)
    if (sa <= 1e-6F) {
      return;
    }
    const float da = std::clamp(static_cast<float>(dst[3]) * (1.0F / 255.0F), 0.0F, 1.0F);
    const float inv_da = 1.0F - da;
    const bool is_overlay = (mode == hal::BlendMode::overlay);
    for (int c = 0; c < 3; ++c) {
      const float cs = std::clamp((src_p[c] * (1.0F / 255.0F)) / sa, 0.0F, 1.0F);
      const float cd =
          (da > 1e-6F) ? std::clamp((static_cast<float>(dst[c]) * (1.0F / 255.0F)) / da, 0.0F, 1.0F)
                       : 0.0F;
      const float blended = is_overlay ? blend_overlay_ch(cd, cs) : blend_soft_light_ch(cd, cs);
      const float out_c =
          sa * da * blended * 255.0F + inv_da * src_p[c] + inv_sa * static_cast<float>(dst[c]);
      dst[c] = clamp_u8(static_cast<int>(std::lround(out_c)));
    }
    dst[3] = clamp_u8(static_cast<int>(std::lround(src_p[3] + static_cast<float>(dst[3]) * inv_sa)));
  }
}

struct OutputCanvas {
  std::uint8_t* pixels = nullptr;
  std::size_t width = 0;
  std::size_t height = 0;
  bool clear_transparent = false;
};

struct ResolvedLayer {
  const std::uint8_t* source_pixels = nullptr;
  std::size_t source_width = 0;
  std::size_t source_height = 0;
  bool source_is_rgba = false;
  bool source_is_straight = false;
  hal::BlendMode blend = hal::BlendMode::source_over;
  float m00 = 1.0F;
  float m10 = 0.0F;
  float m01 = 0.0F;
  float m11 = 1.0F;
  float tx = 0.0F;
  float ty = 0.0F;
  float opacity = 1.0F;
  std::uint32_t opacity_u8 = 255U;
  float crop_x0 = 0.0F;
  float crop_y0 = 0.0F;
  float crop_x1 = 0.0F;
  float crop_y1 = 0.0F;
  bool is_cropped = false;
  bool dst_is_black = false;
};

struct AxisSample {
  std::uint32_t i0 = 0;
  std::uint32_t i1 = 0;
  std::uint32_t f = 0;  // [0, 256]; 257 = out of crop
};

core::ErrorCode validate_render_request(const hal::RenderRequest& request,
                                        hal::TextureDescriptor& out_desc) noexcept {
  if (request.layers.size() > kMaxLayerCount) {
    return core::ErrorCode::invalid_argument;
  }
  // 输出形态完全由请求决定，本次校验取代此前的会话级 configure。
  out_desc = request.output;
  if (out_desc.width == 0 || out_desc.height == 0 || out_desc.width > kMaxTextureSize ||
      out_desc.height > kMaxTextureSize) {
    return core::ErrorCode::invalid_argument;
  }
  if (!contains(kOutputFormats, out_desc.format) ||
      out_desc.kind != hal::TextureKind::cpu_buffer) {
    return core::ErrorCode::unsupported_format;
  }
  if (request.output_color.transfer != hal::TransferFunction::unspecified &&
      !contains(kTransferFunctions, request.output_color.transfer)) {
    return core::ErrorCode::unsupported_format;
  }
  // GDI 与呈现层统一消费 BGRA；请求写 rgba8 只表示接受 RGBA 输入，不改变输出布局。
  out_desc.format = hal::PixelFormat::bgra8;
  for (const hal::RenderLayer& layer : request.layers) {
    if (!layer.texture.valid()) {
      continue;
    }
    const auto* texture = layer.texture.as<hal::GpuTexture>();
    if (texture == nullptr) {
      return core::ErrorCode::invalid_argument;
    }
    if (texture->kind != hal::TextureKind::cpu_buffer ||
        !contains(kOutputFormats, texture->format)) {
      return core::ErrorCode::unsupported_format;
    }
    const float det =
        layer.transform[0] * layer.transform[5] - layer.transform[4] * layer.transform[1];
    if (texture->native_texture == nullptr || texture->width == 0 || texture->height == 0 ||
        std::abs(det) < 1e-8F) {
      return core::ErrorCode::invalid_argument;
    }
  }
  return core::ErrorCode::none;
}

// 首有效层 1:1 铺满整个不透明画布时可跳过整画布清黑。
bool can_skip_initial_clear(const hal::RenderRequest& request, std::size_t output_width,
                            std::size_t output_height, std::size_t& first_active) noexcept {
  first_active = request.layers.size();
  if (request.clear_transparent) {
    return false;
  }
  for (std::size_t i = 0; i < request.layers.size(); ++i) {
    const hal::RenderLayer& layer = request.layers[i];
    if (!layer.texture.valid() || layer.opacity <= 0.0F) {
      continue;
    }
    first_active = i;
    const auto* source = layer.texture.as<hal::GpuTexture>();
    const bool full_crop = (layer.crop_rect[0] <= 0.0F && layer.crop_rect[1] <= 0.0F &&
                            layer.crop_rect[2] >= 1.0F && layer.crop_rect[3] >= 1.0F);
    return full_crop && layer.blend == hal::BlendMode::source_over && layer.opacity >= 1.0F &&
           layer.transform[0] == 1.0F && layer.transform[1] == 0.0F &&
           layer.transform[4] == 0.0F && layer.transform[5] == 1.0F &&
           layer.transform[12] == 0.0F && layer.transform[13] == 0.0F &&
           source->width >= output_width && source->height >= output_height;
  }
  return false;
}

bool row_is_all_opaque_bgra(const std::uint8_t* src_ptr, std::size_t row_pixels) noexcept {
  const std::size_t pairs = row_pixels / 2U;
  std::uint64_t mask = 0xFF000000FF000000ULL;
  for (std::size_t p = 0; p < pairs; ++p) {
    std::uint64_t word = 0;
    std::memcpy(&word, src_ptr + p * sizeof(word), sizeof(word));
    mask &= word;
  }
  if (mask != 0xFF000000FF000000ULL) {
    return false;
  }
  if ((row_pixels & 1U) != 0U) {
    return src_ptr[(row_pixels - 1U) * 4U + 3U] == 255U;
  }
  return true;
}

void blit_row_premult_1to1(std::uint8_t* dst_ptr, const std::uint8_t* src_ptr,
                           std::size_t row_pixels, bool source_is_rgba,
                           bool dst_is_black) noexcept {
  if (!source_is_rgba && row_is_all_opaque_bgra(src_ptr, row_pixels)) {
    // 若整行全不透明（绝大多数视频帧），无论 dst 是否全黑均可直接 memcpy。
    std::memcpy(dst_ptr, src_ptr, row_pixels * 4U);
    return;
  }
  for (std::size_t px = 0; px < row_pixels; ++px) {
    const std::uint8_t* sp = src_ptr + px * 4U;
    std::uint8_t* dp = dst_ptr + px * 4U;
    if (sp[3] == 255U) {
      const auto u = *reinterpret_cast<const std::uint32_t*>(sp);
      *reinterpret_cast<std::uint32_t*>(dp) = source_is_rgba ? swap_rb_u32(u) : u;
    } else if (sp[3] == 0U) {
      if (dst_is_black) {
        *reinterpret_cast<std::uint32_t*>(dp) = 0xFF000000U;
      }
    } else {
      float spf[4];
      fetch_premult_bgra(sp, source_is_rgba, false, spf);
      if (dst_is_black) {
        dp[0] = clamp_u8(static_cast<int>(std::lround(spf[0])));
        dp[1] = clamp_u8(static_cast<int>(std::lround(spf[1])));
        dp[2] = clamp_u8(static_cast<int>(std::lround(spf[2])));
        dp[3] = 255U;
      } else {
        blend_premult_pixel_bgra(dp, spf, hal::BlendMode::source_over);
      }
    }
  }
}

// A) 单位缩放 + 整数平移 + 无裁剪 + 不透明 source_over：快速路径。
void composite_layer_1to1_fast(const OutputCanvas& canvas, const ResolvedLayer& layer) noexcept {
  const auto offset_x = static_cast<std::int64_t>(layer.tx);
  const auto offset_y = static_cast<std::int64_t>(layer.ty);
  const std::int64_t x_begin = std::max<std::int64_t>(0, offset_x);
  const std::int64_t x_end = std::min<std::int64_t>(
      static_cast<std::int64_t>(canvas.width),
      offset_x + static_cast<std::int64_t>(layer.source_width));
  const std::int64_t y_begin = std::max<std::int64_t>(0, offset_y);
  const std::int64_t y_end = std::min<std::int64_t>(
      static_cast<std::int64_t>(canvas.height),
      offset_y + static_cast<std::int64_t>(layer.source_height));
  if (x_begin >= x_end || y_begin >= y_end) {
    return;
  }

  const std::size_t row_pixels = static_cast<std::size_t>(x_end - x_begin);
  const std::size_t src_x_off = static_cast<std::size_t>(x_begin - offset_x);
  const std::size_t dst_x_off = static_cast<std::size_t>(x_begin);
  for (std::int64_t y = y_begin; y < y_end; ++y) {
    const std::size_t src_row = static_cast<std::size_t>(y - offset_y) * layer.source_width;
    const std::size_t dst_row = static_cast<std::size_t>(y) * canvas.width;
    std::uint8_t* dst_ptr = canvas.pixels + (dst_row + dst_x_off) * 4U;
    const std::uint8_t* src_ptr = layer.source_pixels + (src_row + src_x_off) * 4U;
    if (layer.source_is_straight) {
      core::simd::blit_row_1to1_source_over(dst_ptr, src_ptr, row_pixels, layer.source_is_rgba,
                                            layer.dst_is_black);
    } else {
      blit_row_premult_1to1(dst_ptr, src_ptr, row_pixels, layer.source_is_rgba, layer.dst_is_black);
    }
  }
}

void build_axis_x_samples(std::int64_t x_begin, std::size_t span_w, float tx, float inv_sx,
                          float crop_x0, float crop_x1, std::int32_t sw_max,
                          std::vector<AxisSample>& x_samples, std::size_t& valid_x_begin,
                          std::size_t& valid_x_end) {
  x_samples.resize(span_w);
  valid_x_begin = span_w;
  valid_x_end = 0;
  for (std::size_t i = 0; i < span_w; ++i) {
    const float sx =
        (static_cast<float>(x_begin + static_cast<std::int64_t>(i)) + 0.5F - tx) * inv_sx;
    if (sx < crop_x0 || sx >= crop_x1) {
      x_samples[i] = {0U, 0U, 257U};
      continue;
    }
    if (valid_x_begin == span_w) {
      valid_x_begin = i;
    }
    valid_x_end = i + 1;
    const float u = std::clamp(sx - 0.5F, 0.0F, static_cast<float>(sw_max));
    const auto x0 = static_cast<std::int32_t>(u);
    const std::int32_t x1 = std::min(x0 + 1, sw_max);
    x_samples[i] = {static_cast<std::uint32_t>(x0), static_cast<std::uint32_t>(x1),
                    static_cast<std::uint32_t>(std::lround((u - static_cast<float>(x0)) * 256.0F))};
  }
}

inline std::uint32_t mul_div255(std::uint32_t a, std::uint32_t b) noexcept {
  const std::uint32_t t = a * b + 128U;
  return (t + (t >> 8U)) >> 8U;
}

inline std::uint32_t bilinear_channel_q16(std::uint32_t u00, std::uint32_t u10, std::uint32_t u01,
                                          std::uint32_t u11, std::uint32_t shift,
                                          std::uint32_t w00, std::uint32_t w10, std::uint32_t w01,
                                          std::uint32_t w11) noexcept {
  return (((u00 >> shift) & 0xFFU) * w00 + ((u10 >> shift) & 0xFFU) * w10 +
          ((u01 >> shift) & 0xFFU) * w01 + ((u11 >> shift) & 0xFFU) * w11 + 32768U) >>
         16U;
}

void blend_axis_aligned_row(std::uint8_t* dst_row, const std::uint8_t* row0,
                            const std::uint8_t* row1, std::uint32_t fy,
                            const std::vector<AxisSample>& x_samples, std::size_t valid_x_begin,
                            std::size_t valid_x_end, std::int64_t x_begin,
                            const ResolvedLayer& layer) noexcept {
  const std::uint32_t ify = 256U - fy;
  const auto* row0_u32 = reinterpret_cast<const std::uint32_t*>(row0);
  const auto* row1_u32 = reinterpret_cast<const std::uint32_t*>(row1);
  auto* dst_u32 = reinterpret_cast<std::uint32_t*>(dst_row);
  const bool fast_over = (layer.blend == hal::BlendMode::source_over && layer.opacity_u8 == 255U);
  const std::uint32_t r_shift = layer.source_is_rgba ? 0U : 16U;
  const std::uint32_t b_shift = layer.source_is_rgba ? 16U : 0U;

  for (std::size_t i = valid_x_begin; i < valid_x_end; ++i) {
    const AxisSample& xs = x_samples[i];
    if (xs.f > 256U) {
      continue;
    }

    const std::uint32_t u00 = row0_u32[xs.i0];
    const std::uint32_t u10 = row0_u32[xs.i1];
    const std::uint32_t u01 = row1_u32[xs.i0];
    const std::uint32_t u11 = row1_u32[xs.i1];
    if ((u00 | u10 | u01 | u11) == 0U ||
        (layer.source_is_straight && ((u00 | u10 | u01 | u11) & 0xFF000000U) == 0U)) {
      continue;
    }

    const std::uint32_t fx = xs.f;
    const std::uint32_t ifx = 256U - fx;
    const std::uint32_t w00 = ifx * ify;
    const std::uint32_t w10 = fx * ify;
    const std::uint32_t w01 = ifx * fy;
    const std::uint32_t w11 = fx * fy;
    const std::size_t dst_x = static_cast<std::size_t>(x_begin + static_cast<std::int64_t>(i));

    // 全不透明快速路径（绝大多数视频帧）：仅 4 次 32-bit 读 + 1 次 32-bit 写。
    if (((u00 & u10 & u01 & u11) & 0xFF000000U) == 0xFF000000U) {
      const std::uint32_t b = bilinear_channel_q16(u00, u10, u01, u11, b_shift, w00, w10, w01, w11);
      const std::uint32_t g = bilinear_channel_q16(u00, u10, u01, u11, 8U, w00, w10, w01, w11);
      const std::uint32_t r = bilinear_channel_q16(u00, u10, u01, u11, r_shift, w00, w10, w01, w11);
      if (fast_over) {
        dst_u32[dst_x] = 0xFF000000U | (r << 16U) | (g << 8U) | b;
      } else {
        const float sp[4] = {static_cast<float>(b) * layer.opacity,
                             static_cast<float>(g) * layer.opacity,
                             static_cast<float>(r) * layer.opacity, 255.0F * layer.opacity};
        blend_premult_pixel_bgra(dst_row + dst_x * 4U, sp, layer.blend);
      }
      continue;
    }

    // 预乘 Alpha + source_over 整数定点快速路径（覆盖工作空间贴图/文字缩放叠加）：
    // 消除逐像素浮点采样与 std::lround，在保持精确双线性与预乘混合语义的同时大幅降低 CPU 开销。
    if (!layer.source_is_straight && fast_over) {
      const std::uint32_t sb =
          bilinear_channel_q16(u00, u10, u01, u11, b_shift, w00, w10, w01, w11);
      const std::uint32_t sg = bilinear_channel_q16(u00, u10, u01, u11, 8U, w00, w10, w01, w11);
      const std::uint32_t sr =
          bilinear_channel_q16(u00, u10, u01, u11, r_shift, w00, w10, w01, w11);
      const std::uint32_t sa = bilinear_channel_q16(u00, u10, u01, u11, 24U, w00, w10, w01, w11);
      if (sa == 255U) {
        dst_u32[dst_x] = 0xFF000000U | (sr << 16U) | (sg << 8U) | sb;
      } else if (sa > 0U || (sb | sg | sr) != 0U) {
        const std::uint32_t d = dst_u32[dst_x];
        const std::uint32_t inv_sa = 255U - sa;
        const std::uint32_t ob = std::min<std::uint32_t>(255U, sb + mul_div255(d & 0xFFU, inv_sa));
        const std::uint32_t og =
            std::min<std::uint32_t>(255U, sg + mul_div255((d >> 8U) & 0xFFU, inv_sa));
        const std::uint32_t or_ =
            std::min<std::uint32_t>(255U, sr + mul_div255((d >> 16U) & 0xFFU, inv_sa));
        const std::uint32_t oa =
            std::min<std::uint32_t>(255U, sa + mul_div255((d >> 24U) & 0xFFU, inv_sa));
        dst_u32[dst_x] = (oa << 24U) | (or_ << 16U) | (og << 8U) | ob;
      }
      continue;
    }

    const std::uint8_t* p00 = row0 + static_cast<std::size_t>(xs.i0) * 4U;
    const std::uint8_t* p10 = row0 + static_cast<std::size_t>(xs.i1) * 4U;
    const std::uint8_t* p01 = row1 + static_cast<std::size_t>(xs.i0) * 4U;
    const std::uint8_t* p11 = row1 + static_cast<std::size_t>(xs.i1) * 4U;

    float c00[4], c10[4], c01[4], c11[4];
    fetch_premult_bgra(p00, layer.source_is_rgba, layer.source_is_straight, c00);
    fetch_premult_bgra(p10, layer.source_is_rgba, layer.source_is_straight, c10);
    fetch_premult_bgra(p01, layer.source_is_rgba, layer.source_is_straight, c01);
    fetch_premult_bgra(p11, layer.source_is_rgba, layer.source_is_straight, c11);
    const float scale = layer.opacity * (1.0F / 65536.0F);
    const float sp[4] = {
        (c00[0] * static_cast<float>(w00) + c10[0] * static_cast<float>(w10) +
         c01[0] * static_cast<float>(w01) + c11[0] * static_cast<float>(w11)) *
            scale,
        (c00[1] * static_cast<float>(w00) + c10[1] * static_cast<float>(w10) +
         c01[1] * static_cast<float>(w01) + c11[1] * static_cast<float>(w11)) *
            scale,
        (c00[2] * static_cast<float>(w00) + c10[2] * static_cast<float>(w10) +
         c01[2] * static_cast<float>(w01) + c11[2] * static_cast<float>(w11)) *
            scale,
        (c00[3] * static_cast<float>(w00) + c10[3] * static_cast<float>(w10) +
         c01[3] * static_cast<float>(w01) + c11[3] * static_cast<float>(w11)) *
            scale,
    };
    blend_premult_pixel_bgra(dst_row + dst_x * 4U, sp, layer.blend);
  }
}

// B1) 轴对齐缩放/平移（无旋转/错切）：预计算行列 Q8 定点双线性权重，消除逐像素浮点与 floor/lround，
//     在保持完整 Premultiplied 双线性采样质量的同时大幅提升 CPU 兜底吞吐。
void composite_layer_axis_aligned(const OutputCanvas& canvas, const ResolvedLayer& layer) {
  const float inv_sx = 1.0F / layer.m00;
  const float inv_sy = 1.0F / layer.m11;
  const auto sw_max = static_cast<std::int32_t>(layer.source_width - 1U);
  const auto sh_max = static_cast<std::int32_t>(layer.source_height - 1U);

  const std::int64_t x_begin = std::max<std::int64_t>(
      0, static_cast<std::int64_t>(std::floor(layer.m00 * layer.crop_x0 + layer.tx)));
  const std::int64_t x_end = std::min<std::int64_t>(
      static_cast<std::int64_t>(canvas.width),
      static_cast<std::int64_t>(std::ceil(layer.m00 * layer.crop_x1 + layer.tx)));
  const std::int64_t y_begin = std::max<std::int64_t>(
      0, static_cast<std::int64_t>(std::floor(layer.m11 * layer.crop_y0 + layer.ty)));
  const std::int64_t y_end = std::min<std::int64_t>(
      static_cast<std::int64_t>(canvas.height),
      static_cast<std::int64_t>(std::ceil(layer.m11 * layer.crop_y1 + layer.ty)));
  if (x_begin >= x_end || y_begin >= y_end) {
    return;
  }

  std::vector<AxisSample> x_samples;
  std::size_t valid_x_begin = 0;
  std::size_t valid_x_end = 0;
  build_axis_x_samples(x_begin, static_cast<std::size_t>(x_end - x_begin), layer.tx, inv_sx,
                       layer.crop_x0, layer.crop_x1, sw_max, x_samples, valid_x_begin, valid_x_end);
  if (valid_x_begin >= valid_x_end) {
    return;
  }

  for (std::int64_t y = y_begin; y < y_end; ++y) {
    const float sy = (static_cast<float>(y) + 0.5F - layer.ty) * inv_sy;
    if (sy < layer.crop_y0 || sy >= layer.crop_y1) {
      continue;
    }
    const float v = std::clamp(sy - 0.5F, 0.0F, static_cast<float>(sh_max));
    const auto y0 = static_cast<std::int32_t>(v);
    const std::int32_t y1 = std::min(y0 + 1, sh_max);
    const std::uint32_t fy =
        static_cast<std::uint32_t>(std::lround((v - static_cast<float>(y0)) * 256.0F));

    const std::uint8_t* row0 =
        layer.source_pixels + static_cast<std::size_t>(y0) * layer.source_width * 4U;
    const std::uint8_t* row1 =
        layer.source_pixels + static_cast<std::size_t>(y1) * layer.source_width * 4U;
    std::uint8_t* dst_row = canvas.pixels + static_cast<std::size_t>(y) * canvas.width * 4U;
    blend_axis_aligned_row(dst_row, row0, row1, fy, x_samples, valid_x_begin, valid_x_end, x_begin,
                           layer);
  }
}

inline void sample_bilinear_premult(const ResolvedLayer& layer, float sx, float sy,
                                    std::int32_t sw_max, std::int32_t sh_max,
                                    float out[4]) noexcept {
  // 双线性采样（中心对齐 sx - 0.5, sy - 0.5，ClampToEdge）。
  const float u = std::clamp(sx - 0.5F, 0.0F, static_cast<float>(sw_max));
  const float v = std::clamp(sy - 0.5F, 0.0F, static_cast<float>(sh_max));
  const auto x0 = static_cast<std::int32_t>(std::floor(u));
  const auto y0 = static_cast<std::int32_t>(std::floor(v));
  const std::int32_t x1 = std::min(x0 + 1, sw_max);
  const std::int32_t y1 = std::min(y0 + 1, sh_max);
  const float fx = u - static_cast<float>(x0);
  const float fy = v - static_cast<float>(y0);

  const std::uint8_t* p00 =
      layer.source_pixels +
      (static_cast<std::size_t>(y0) * layer.source_width + static_cast<std::size_t>(x0)) * 4U;
  const std::uint8_t* p10 =
      layer.source_pixels +
      (static_cast<std::size_t>(y0) * layer.source_width + static_cast<std::size_t>(x1)) * 4U;
  const std::uint8_t* p01 =
      layer.source_pixels +
      (static_cast<std::size_t>(y1) * layer.source_width + static_cast<std::size_t>(x0)) * 4U;
  const std::uint8_t* p11 =
      layer.source_pixels +
      (static_cast<std::size_t>(y1) * layer.source_width + static_cast<std::size_t>(x1)) * 4U;

  float c00[4], c10[4], c01[4], c11[4];
  fetch_premult_bgra(p00, layer.source_is_rgba, layer.source_is_straight, c00);
  fetch_premult_bgra(p10, layer.source_is_rgba, layer.source_is_straight, c10);
  fetch_premult_bgra(p01, layer.source_is_rgba, layer.source_is_straight, c01);
  fetch_premult_bgra(p11, layer.source_is_rgba, layer.source_is_straight, c11);

  const float w00 = (1.0F - fx) * (1.0F - fy);
  const float w10 = fx * (1.0F - fy);
  const float w01 = (1.0F - fx) * fy;
  const float w11 = fx * fy;
  for (int ch = 0; ch < 4; ++ch) {
    out[ch] = (c00[ch] * w00 + c10[ch] * w10 + c01[ch] * w01 + c11[ch] * w11) * layer.opacity;
  }
}

// B2) 完整 2D 仿射变换 + Premultiplied Alpha 双线性采样：
// 先把源图四角投影到目标画布求紧凑包围盒，跳过画布空白区。
void composite_layer_affine(const OutputCanvas& canvas, const ResolvedLayer& layer) noexcept {
  const float sw = static_cast<float>(layer.source_width);
  const float sh = static_cast<float>(layer.source_height);
  const float cx[4] = {layer.tx, layer.m00 * sw + layer.tx, layer.m01 * sh + layer.tx,
                       layer.m00 * sw + layer.m01 * sh + layer.tx};
  const float cy[4] = {layer.ty, layer.m10 * sw + layer.ty, layer.m11 * sh + layer.ty,
                       layer.m10 * sw + layer.m11 * sh + layer.ty};
  const float min_x = std::min({cx[0], cx[1], cx[2], cx[3]});
  const float max_x = std::max({cx[0], cx[1], cx[2], cx[3]});
  const float min_y = std::min({cy[0], cy[1], cy[2], cy[3]});
  const float max_y = std::max({cy[0], cy[1], cy[2], cy[3]});

  const std::int64_t x_begin =
      std::max<std::int64_t>(0, static_cast<std::int64_t>(std::floor(min_x)));
  const std::int64_t x_end = std::min<std::int64_t>(
      static_cast<std::int64_t>(canvas.width), static_cast<std::int64_t>(std::ceil(max_x)));
  const std::int64_t y_begin =
      std::max<std::int64_t>(0, static_cast<std::int64_t>(std::floor(min_y)));
  const std::int64_t y_end = std::min<std::int64_t>(
      static_cast<std::int64_t>(canvas.height), static_cast<std::int64_t>(std::ceil(max_y)));
  if (x_begin >= x_end || y_begin >= y_end) {
    return;
  }

  const float det = layer.m00 * layer.m11 - layer.m01 * layer.m10;
  const float inv_det = 1.0F / det;
  const float ia = layer.m11 * inv_det;
  const float ib = -layer.m01 * inv_det;
  const float ic = -layer.m10 * inv_det;
  const float id = layer.m00 * inv_det;

  const auto sw_max = static_cast<std::int32_t>(layer.source_width - 1U);
  const auto sh_max = static_cast<std::int32_t>(layer.source_height - 1U);

  for (std::int64_t y = y_begin; y < y_end; ++y) {
    const float dy = static_cast<float>(y) + 0.5F - layer.ty;
    std::uint8_t* dst_row_bytes = canvas.pixels + static_cast<std::size_t>(y) * canvas.width * 4U;
    for (std::int64_t x = x_begin; x < x_end; ++x) {
      const float dx = static_cast<float>(x) + 0.5F - layer.tx;
      const float sx = ia * dx + ib * dy;
      const float sy = ic * dx + id * dy;
      if (sx < layer.crop_x0 || sx >= layer.crop_x1 || sy < layer.crop_y0 || sy >= layer.crop_y1) {
        continue;
      }
      float sp[4];
      sample_bilinear_premult(layer, sx, sy, sw_max, sh_max, sp);
      blend_premult_pixel_bgra(dst_row_bytes + static_cast<std::size_t>(x) * 4U, sp, layer.blend);
    }
  }
}

void composite_layer_into_output(const OutputCanvas& canvas, const hal::RenderLayer& render_layer,
                                 bool dst_is_black) {
  const auto* source = render_layer.texture.as<hal::GpuTexture>();
  const float crop_u0 = std::clamp(render_layer.crop_rect[0], 0.0F, 1.0F);
  const float crop_v0 = std::clamp(render_layer.crop_rect[1], 0.0F, 1.0F);
  const float crop_u1 = std::clamp(render_layer.crop_rect[2], 0.0F, 1.0F);
  const float crop_v1 = std::clamp(render_layer.crop_rect[3], 0.0F, 1.0F);
  if (crop_u1 <= crop_u0 || crop_v1 <= crop_v0) {
    return;
  }

  ResolvedLayer layer;
  layer.source_pixels = static_cast<const std::uint8_t*>(source->native_texture);
  layer.source_width = source->width;
  layer.source_height = source->height;
  layer.source_is_rgba = (source->format == hal::PixelFormat::rgba8);
  layer.source_is_straight = (source->color.alpha == hal::AlphaMode::straight);
  layer.blend = render_layer.blend;
  layer.m00 = render_layer.transform[0];
  layer.m10 = render_layer.transform[1];
  layer.m01 = render_layer.transform[4];
  layer.m11 = render_layer.transform[5];
  layer.tx = render_layer.transform[12];
  layer.ty = render_layer.transform[13];
  layer.opacity = std::clamp(render_layer.opacity, 0.0F, 1.0F);
  layer.opacity_u8 = static_cast<std::uint32_t>(std::lround(layer.opacity * 255.0F));
  layer.crop_x0 = crop_u0 * static_cast<float>(layer.source_width);
  layer.crop_y0 = crop_v0 * static_cast<float>(layer.source_height);
  layer.crop_x1 = crop_u1 * static_cast<float>(layer.source_width);
  layer.crop_y1 = crop_v1 * static_cast<float>(layer.source_height);
  layer.is_cropped = (crop_u0 > 0.0F || crop_v0 > 0.0F || crop_u1 < 1.0F || crop_v1 < 1.0F);
  layer.dst_is_black = dst_is_black;

  const bool is_identity_linear =
      (layer.m00 == 1.0F && layer.m10 == 0.0F && layer.m01 == 0.0F && layer.m11 == 1.0F);
  if (!layer.is_cropped && layer.blend == hal::BlendMode::source_over &&
      layer.opacity_u8 == 255U && is_identity_linear && layer.tx == std::floor(layer.tx) &&
      layer.ty == std::floor(layer.ty) && !canvas.clear_transparent) {
    composite_layer_1to1_fast(canvas, layer);
    return;
  }

  if (layer.m10 == 0.0F && layer.m01 == 0.0F && layer.m00 > 0.0F && layer.m11 > 0.0F) {
    composite_layer_axis_aligned(canvas, layer);
    return;
  }

  composite_layer_affine(canvas, layer);
}

struct MaskLayerSampler {
  ResolvedLayer layer{};
  float ia = 1.0F;
  float ib = 0.0F;
  float ic = 0.0F;
  float id = 1.0F;
  std::int32_t sw_max = 0;
  std::int32_t sh_max = 0;
  bool active = false;
};

core::ErrorCode validate_and_resolve_mask_layer(const hal::RenderLayer& input,
                                                MaskLayerSampler& out) noexcept {
  out = {};
  if (!input.texture.valid()) {
    return core::ErrorCode::none;
  }
  const auto* tex = input.texture.as<hal::GpuTexture>();
  if (tex == nullptr || tex->native_texture == nullptr || tex->width == 0 || tex->height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  if (tex->kind != hal::TextureKind::cpu_buffer || !contains(kOutputFormats, tex->format)) {
    return core::ErrorCode::unsupported_format;
  }

  const float opacity = std::clamp(input.opacity, 0.0F, 1.0F);
  const float crop_u0 = std::clamp(input.crop_rect[0], 0.0F, 1.0F);
  const float crop_v0 = std::clamp(input.crop_rect[1], 0.0F, 1.0F);
  const float crop_u1 = std::clamp(input.crop_rect[2], 0.0F, 1.0F);
  const float crop_v1 = std::clamp(input.crop_rect[3], 0.0F, 1.0F);
  const float m00 = input.transform[0];
  const float m10 = input.transform[1];
  const float m01 = input.transform[4];
  const float m11 = input.transform[5];
  const float det = m00 * m11 - m01 * m10;
  if (opacity <= 0.0F || crop_u1 <= crop_u0 || crop_v1 <= crop_v0 || std::abs(det) < 1e-8F) {
    return core::ErrorCode::none;
  }

  out.layer.source_pixels = static_cast<const std::uint8_t*>(tex->native_texture);
  out.layer.source_width = tex->width;
  out.layer.source_height = tex->height;
  out.layer.source_is_rgba = (tex->format == hal::PixelFormat::rgba8);
  out.layer.source_is_straight = (tex->color.alpha == hal::AlphaMode::straight);
  out.layer.m00 = m00;
  out.layer.m10 = m10;
  out.layer.m01 = m01;
  out.layer.m11 = m11;
  out.layer.tx = input.transform[12];
  out.layer.ty = input.transform[13];
  out.layer.opacity = opacity;
  out.layer.crop_x0 = crop_u0 * static_cast<float>(tex->width);
  out.layer.crop_y0 = crop_v0 * static_cast<float>(tex->height);
  out.layer.crop_x1 = crop_u1 * static_cast<float>(tex->width);
  out.layer.crop_y1 = crop_v1 * static_cast<float>(tex->height);

  const float inv_det = 1.0F / det;
  out.ia = m11 * inv_det;
  out.ib = -m01 * inv_det;
  out.ic = -m10 * inv_det;
  out.id = m00 * inv_det;
  out.sw_max = static_cast<std::int32_t>(tex->width - 1U);
  out.sh_max = static_cast<std::int32_t>(tex->height - 1U);
  out.active = true;
  return core::ErrorCode::none;
}

inline bool sample_mask_layer_bgra(const MaskLayerSampler& sampler, float px, float py,
                                   float out[4]) noexcept {
  if (!sampler.active) {
    out[0] = 0.0F;
    out[1] = 0.0F;
    out[2] = 0.0F;
    out[3] = 0.0F;
    return false;
  }
  const float dx = px - sampler.layer.tx;
  const float dy = py - sampler.layer.ty;
  const float sx = sampler.ia * dx + sampler.ib * dy;
  const float sy = sampler.ic * dx + sampler.id * dy;
  if (sx < sampler.layer.crop_x0 || sx >= sampler.layer.crop_x1 || sy < sampler.layer.crop_y0 ||
      sy >= sampler.layer.crop_y1) {
    out[0] = 0.0F;
    out[1] = 0.0F;
    out[2] = 0.0F;
    out[3] = 0.0F;
    return false;
  }
  sample_bilinear_premult(sampler.layer, sx, sy, sampler.sw_max, sampler.sh_max, out);
  return true;
}

inline float compute_mask_weight_bgra(const float mp[4], hal::MaskMode mode) noexcept {
  constexpr float kInv255 = 1.0F / 255.0F;
  switch (mode) {
    case hal::MaskMode::alpha:
      return std::clamp(mp[3] * kInv255, 0.0F, 1.0F);
    case hal::MaskMode::inv_alpha:
      return 1.0F - std::clamp(mp[3] * kInv255, 0.0F, 1.0F);
    case hal::MaskMode::luma:
      return std::clamp((0.2126F * mp[2] + 0.7152F * mp[1] + 0.0722F * mp[0]) * kInv255, 0.0F,
                        1.0F);
    case hal::MaskMode::inv_luma:
      return 1.0F - std::clamp((0.2126F * mp[2] + 0.7152F * mp[1] + 0.0722F * mp[0]) * kInv255,
                               0.0F, 1.0F);
  }
  return 0.0F;
}

}  // namespace

core::SerialExecutor& DesktopGpuContext::executor() noexcept { return strand_; }

core::FrameBufferPool& DesktopGpuContext::texture_pool(
    const hal::TextureDescriptor& descriptor) {
  for (Entry& entry : pools_) {
    if (entry.descriptor == descriptor) {
      return *entry.pool;
    }
  }
  pools_.push_back(
      Entry{descriptor, std::make_unique<core::FrameBufferPool>(texture_traits(descriptor))});
  return *pools_.back().pool;
}

core::Expected<hal::ImportedTexture> DesktopGpuContext::import_texture(
    const hal::ExternalTexture& external) {
  if (external.native_handle == nullptr || external.width == 0 || external.height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  if (external.kind != hal::TextureKind::cpu_buffer) {
    return core::ErrorCode::unsupported_format;
  }

  if (!imported_pool_) {
    imported_pool_ = std::make_unique<core::FrameBufferPool>(imported_texture_traits(), 32);
  }
  core::BufferHandle handle = imported_pool_->acquire();
  if (!handle.valid()) {
    return core::ErrorCode::render_failed;
  }
  auto* storage = hal::texture_storage_cast<DesktopTexture>(handle.data());
  storage->native_texture = external.native_handle;
  storage->completion_fence = 0;
  storage->width = external.width;
  storage->height = external.height;
  storage->format = external.format;
  storage->kind = external.kind;
  storage->color = external.color;
  storage->owner = external.owner;

  hal::ImportedTexture imported;
  imported.frame = core::FrameRef(std::move(handle));
  imported.completion_fence = 0;
  return imported;
}

hal::RendererCapabilities DesktopCpuRenderer::query_capabilities() const noexcept {
  return hal::RendererCapabilities{
      .max_texture_width = kMaxTextureSize,
      .max_texture_height = kMaxTextureSize,
      .max_layer_count = kMaxLayerCount,
      .supported_output_formats = std::span<const hal::PixelFormat>(
          kOutputFormats.data(), kOutputFormats.size()),
      .supported_transfer_functions = std::span<const hal::TransferFunction>(
          kTransferFunctions.data(), kTransferFunctions.size()),
  };
}

core::Task<core::Expected<hal::RenderResult>> DesktopCpuRenderer::render(
    const hal::RenderRequest& request, const core::VideoToken& token) {
  if (token.cancelled()) {
    co_return core::Expected<hal::RenderResult>(core::ErrorCode::cancelled);
  }
  hal::TextureDescriptor out_desc{};
  if (const core::ErrorCode err = validate_render_request(request, out_desc);
      err != core::ErrorCode::none) {
    co_return core::Expected<hal::RenderResult>(err);
  }

  const auto started = std::chrono::steady_clock::now();
  core::BufferHandle handle = context_.texture_pool(out_desc).acquire();
  if (!handle.valid()) {
    co_return core::Expected<hal::RenderResult>(core::ErrorCode::render_failed);
  }
  auto* output = hal::texture_storage_cast<DesktopTexture>(handle.data());
  output->native_texture = output->pixels.data();
  output->completion_fence = 0;
  output->color = request.output_color;
  output->color.alpha = hal::AlphaMode::premultiplied;

  const OutputCanvas canvas{
      .pixels = output->pixels.data(),
      .width = out_desc.width,
      .height = out_desc.height,
      .clear_transparent = request.clear_transparent,
  };

  std::size_t first_active = request.layers.size();
  const bool skip_initial_clear =
      can_skip_initial_clear(request, canvas.width, canvas.height, first_active);
  if (!skip_initial_clear) {
    auto* words = reinterpret_cast<std::uint32_t*>(canvas.pixels);
    const std::uint32_t clear_px = request.clear_transparent ? 0x00000000U : 0xFF000000U;
    std::fill_n(words, canvas.width * canvas.height, clear_px);
  }

  for (std::size_t layer_index = 0; layer_index < request.layers.size(); ++layer_index) {
    const hal::RenderLayer& layer = request.layers[layer_index];
    if (!layer.texture.valid() || layer.opacity <= 0.0F) {
      continue;
    }
    const bool dst_is_black = skip_initial_clear && (layer_index == first_active);
    composite_layer_into_output(canvas, layer, dst_is_black);
  }

  hal::RenderResult result;
  result.frame = core::FrameRef(std::move(handle));
  result.completion_fence = 0;
  result.render_latency = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started);
  latency_ = result.render_latency;
  co_return result;
}

core::Task<core::Expected<hal::RenderResult>> DesktopCpuRenderer::render(
    const hal::MaskApplyRequest& request, const core::VideoToken& token) {
  if (token.cancelled()) {
    co_return core::Expected<hal::RenderResult>(core::ErrorCode::cancelled);
  }

  hal::TextureDescriptor out_desc = request.output;
  if (out_desc.width == 0 || out_desc.height == 0 || out_desc.width > kMaxTextureSize ||
      out_desc.height > kMaxTextureSize) {
    co_return core::Expected<hal::RenderResult>(core::ErrorCode::invalid_argument);
  }
  if (!contains(kOutputFormats, out_desc.format) ||
      out_desc.kind != hal::TextureKind::cpu_buffer) {
    co_return core::Expected<hal::RenderResult>(core::ErrorCode::unsupported_format);
  }
  if (request.output_color.transfer != hal::TransferFunction::unspecified &&
      !contains(kTransferFunctions, request.output_color.transfer)) {
    co_return core::Expected<hal::RenderResult>(core::ErrorCode::unsupported_format);
  }
  out_desc.format = hal::PixelFormat::bgra8;

  MaskLayerSampler content_sampler{};
  if (const core::ErrorCode err =
          validate_and_resolve_mask_layer(request.content, content_sampler);
      err != core::ErrorCode::none) {
    co_return core::Expected<hal::RenderResult>(err);
  }
  MaskLayerSampler matte_sampler{};
  if (const core::ErrorCode err = validate_and_resolve_mask_layer(request.matte, matte_sampler);
      err != core::ErrorCode::none) {
    co_return core::Expected<hal::RenderResult>(err);
  }

  const auto started = std::chrono::steady_clock::now();
  core::BufferHandle handle = context_.texture_pool(out_desc).acquire();
  if (!handle.valid()) {
    co_return core::Expected<hal::RenderResult>(core::ErrorCode::render_failed);
  }
  auto* output = hal::texture_storage_cast<DesktopTexture>(handle.data());
  output->native_texture = output->pixels.data();
  output->completion_fence = 0;
  output->color = request.output_color;
  output->color.alpha = hal::AlphaMode::premultiplied;

  const std::size_t out_w = out_desc.width;
  const std::size_t out_h = out_desc.height;
  auto* words = reinterpret_cast<std::uint32_t*>(output->pixels.data());
  std::fill_n(words, out_w * out_h, 0x00000000U);

  const bool matte_zero_kills_all =
      !matte_sampler.active &&
      (request.mode == hal::MaskMode::alpha || request.mode == hal::MaskMode::luma);
  if (content_sampler.active && !matte_zero_kills_all) {
    const ResolvedLayer& cl = content_sampler.layer;
    const float sw = static_cast<float>(cl.source_width);
    const float sh = static_cast<float>(cl.source_height);
    const float cx[4] = {cl.tx, cl.m00 * sw + cl.tx, cl.m01 * sh + cl.tx,
                         cl.m00 * sw + cl.m01 * sh + cl.tx};
    const float cy[4] = {cl.ty, cl.m10 * sw + cl.ty, cl.m11 * sh + cl.ty,
                         cl.m10 * sw + cl.m11 * sh + cl.ty};
    const std::int64_t x_begin = std::max<std::int64_t>(
        0, static_cast<std::int64_t>(std::floor(std::min({cx[0], cx[1], cx[2], cx[3]}))));
    const std::int64_t x_end = std::min<std::int64_t>(
        static_cast<std::int64_t>(out_w),
        static_cast<std::int64_t>(std::ceil(std::max({cx[0], cx[1], cx[2], cx[3]}))));
    const std::int64_t y_begin = std::max<std::int64_t>(
        0, static_cast<std::int64_t>(std::floor(std::min({cy[0], cy[1], cy[2], cy[3]}))));
    const std::int64_t y_end = std::min<std::int64_t>(
        static_cast<std::int64_t>(out_h),
        static_cast<std::int64_t>(std::ceil(std::max({cy[0], cy[1], cy[2], cy[3]}))));

    for (std::int64_t y = y_begin; y < y_end; ++y) {
      const float py = static_cast<float>(y) + 0.5F;
      std::uint8_t* dst_row = output->pixels.data() + static_cast<std::size_t>(y) * out_w * 4U;
      for (std::int64_t x = x_begin; x < x_end; ++x) {
        const float px = static_cast<float>(x) + 0.5F;
        float cp[4];
        if (!sample_mask_layer_bgra(content_sampler, px, py, cp)) {
          continue;
        }
        float mp[4] = {0.0F, 0.0F, 0.0F, 0.0F};
        static_cast<void>(sample_mask_layer_bgra(matte_sampler, px, py, mp));
        const float w = compute_mask_weight_bgra(mp, request.mode);
        if (w <= 0.0F) {
          continue;
        }
        std::uint8_t* dp = dst_row + static_cast<std::size_t>(x) * 4U;
        dp[0] = clamp_u8(static_cast<int>(std::lround(cp[0] * w)));
        dp[1] = clamp_u8(static_cast<int>(std::lround(cp[1] * w)));
        dp[2] = clamp_u8(static_cast<int>(std::lround(cp[2] * w)));
        dp[3] = clamp_u8(static_cast<int>(std::lround(cp[3] * w)));
      }
    }
  }

  hal::RenderResult result;
  result.frame = core::FrameRef(std::move(handle));
  result.completion_fence = 0;
  result.render_latency = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started);
  latency_ = result.render_latency;
  co_return result;
}

}  // namespace yacut::platform::common
