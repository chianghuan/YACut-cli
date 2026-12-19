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
  return (px & 0xFF00FF00U) | ((px & 0x000000FFU) << 16) | ((px & 0x00FF0000U) >> 16);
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
  if (request.layers.size() > kMaxLayerCount) {
    co_return core::Expected<hal::RenderResult>(core::ErrorCode::invalid_argument);
  }
  // 输出形态完全由请求决定，本次校验取代此前的会话级 configure。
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
  // GDI 与呈现层统一消费 BGRA；请求写 rgba8 只表示接受 RGBA 输入，不改变输出布局。
  out_desc.format = hal::PixelFormat::bgra8;
  for (const hal::RenderLayer& layer : request.layers) {
    if (!layer.texture.valid()) {
      continue;
    }
    const auto* texture = layer.texture.as<hal::GpuTexture>();
    if (texture == nullptr) {
      co_return core::Expected<hal::RenderResult>(core::ErrorCode::invalid_argument);
    }
    if (texture->kind != hal::TextureKind::cpu_buffer ||
        !contains(kOutputFormats, texture->format)) {
      co_return core::Expected<hal::RenderResult>(core::ErrorCode::unsupported_format);
    }
    const float det =
        layer.transform[0] * layer.transform[5] - layer.transform[4] * layer.transform[1];
    if (texture->native_texture == nullptr || texture->width == 0 || texture->height == 0 ||
        std::abs(det) < 1e-8F) {
      co_return core::Expected<hal::RenderResult>(core::ErrorCode::invalid_argument);
    }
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

  const std::size_t output_width = out_desc.width;
  const std::size_t output_height = out_desc.height;
  auto* output_pixels = output->pixels.data();

  // 首有效层 1:1 铺满整个不透明画布时可跳过整画布清黑。
  std::size_t first_active = request.layers.size();
  bool skip_initial_clear = false;
  if (!request.clear_transparent) {
    for (std::size_t i = 0; i < request.layers.size(); ++i) {
      const hal::RenderLayer& layer = request.layers[i];
      if (!layer.texture.valid() || layer.opacity <= 0.0F) {
        continue;
      }
      first_active = i;
      const auto* source = layer.texture.as<hal::GpuTexture>();
      const bool full_crop = (layer.crop_rect[0] <= 0.0F && layer.crop_rect[1] <= 0.0F &&
                              layer.crop_rect[2] >= 1.0F && layer.crop_rect[3] >= 1.0F);
      if (full_crop && layer.blend == hal::BlendMode::source_over && layer.opacity >= 1.0F &&
          layer.transform[0] == 1.0F && layer.transform[1] == 0.0F &&
          layer.transform[4] == 0.0F && layer.transform[5] == 1.0F &&
          layer.transform[12] == 0.0F && layer.transform[13] == 0.0F &&
          source->width >= output_width && source->height >= output_height) {
        skip_initial_clear = true;
      }
      break;
    }
  }

  if (!skip_initial_clear) {
    auto* words = reinterpret_cast<std::uint32_t*>(output_pixels);
    const std::uint32_t clear_px = request.clear_transparent ? 0x00000000U : 0xFF000000U;
    std::fill_n(words, output_width * output_height, clear_px);
  }

  for (std::size_t layer_index = 0; layer_index < request.layers.size(); ++layer_index) {
    const hal::RenderLayer& layer = request.layers[layer_index];
    if (!layer.texture.valid() || layer.opacity <= 0.0F) {
      continue;
    }
    const bool dst_is_black = skip_initial_clear && (layer_index == first_active);
    const auto* source = layer.texture.as<hal::GpuTexture>();
    const float m00 = layer.transform[0];
    const float m10 = layer.transform[1];
    const float m01 = layer.transform[4];
    const float m11 = layer.transform[5];
    const float tx = layer.transform[12];
    const float ty = layer.transform[13];
    const float opacity = std::clamp(layer.opacity, 0.0F, 1.0F);
    const std::uint32_t opacity_u8 = static_cast<std::uint32_t>(std::lround(opacity * 255.0F));
    const bool source_is_rgba = source->format == hal::PixelFormat::rgba8;
    const bool source_is_straight = (source->color.alpha == hal::AlphaMode::straight);
    const auto* source_pixels = static_cast<const std::uint8_t*>(source->native_texture);
    const std::size_t source_width = source->width;
    const std::size_t source_height = source->height;

    const float crop_u0 = std::clamp(layer.crop_rect[0], 0.0F, 1.0F);
    const float crop_v0 = std::clamp(layer.crop_rect[1], 0.0F, 1.0F);
    const float crop_u1 = std::clamp(layer.crop_rect[2], 0.0F, 1.0F);
    const float crop_v1 = std::clamp(layer.crop_rect[3], 0.0F, 1.0F);
    if (crop_u1 <= crop_u0 || crop_v1 <= crop_v0) {
      continue;
    }
    const float crop_x0 = crop_u0 * static_cast<float>(source_width);
    const float crop_y0 = crop_v0 * static_cast<float>(source_height);
    const float crop_x1 = crop_u1 * static_cast<float>(source_width);
    const float crop_y1 = crop_v1 * static_cast<float>(source_height);
    const bool is_cropped = (crop_u0 > 0.0F || crop_v0 > 0.0F || crop_u1 < 1.0F || crop_v1 < 1.0F);

    const bool is_identity_linear =
        (m00 == 1.0F && m10 == 0.0F && m01 == 0.0F && m11 == 1.0F);

    // A) 单位缩放 + 整数平移 + 无裁剪 + 不透明 source_over：快速路径。
    if (!is_cropped && layer.blend == hal::BlendMode::source_over && opacity_u8 == 255U &&
        is_identity_linear && tx == std::floor(tx) && ty == std::floor(ty) &&
        !request.clear_transparent) {
      const auto offset_x = static_cast<std::int64_t>(tx);
      const auto offset_y = static_cast<std::int64_t>(ty);
      const std::int64_t x_begin = std::max<std::int64_t>(0, offset_x);
      const std::int64_t x_end = std::min<std::int64_t>(
          static_cast<std::int64_t>(output_width),
          offset_x + static_cast<std::int64_t>(source_width));
      const std::int64_t y_begin = std::max<std::int64_t>(0, offset_y);
      const std::int64_t y_end = std::min<std::int64_t>(
          static_cast<std::int64_t>(output_height),
          offset_y + static_cast<std::int64_t>(source_height));
      if (x_begin < x_end && y_begin < y_end) {
        const std::size_t row_pixels = static_cast<std::size_t>(x_end - x_begin);
        const std::size_t src_x_off = static_cast<std::size_t>(x_begin - offset_x);
        const std::size_t dst_x_off = static_cast<std::size_t>(x_begin);
        for (std::int64_t y = y_begin; y < y_end; ++y) {
          const std::size_t src_row = static_cast<std::size_t>(y - offset_y) * source_width;
          const std::size_t dst_row = static_cast<std::size_t>(y) * output_width;
          if (source_is_straight) {
            core::simd::blit_row_1to1_source_over(
                output_pixels + (dst_row + dst_x_off) * 4,
                source_pixels + (src_row + src_x_off) * 4, row_pixels, source_is_rgba,
                dst_is_black);
          } else {
            std::uint8_t* dst_ptr = output_pixels + (dst_row + dst_x_off) * 4;
            const std::uint8_t* src_ptr = source_pixels + (src_row + src_x_off) * 4;
            if (!source_is_rgba) {
              // 若整行全不透明（绝大多数视频帧），无论 dst 是否全黑均可直接 memcpy。
              const auto* s64 = reinterpret_cast<const std::uint64_t*>(src_ptr);
              const std::size_t pairs = row_pixels / 2U;
              std::uint64_t mask = 0xFF000000FF000000ULL;
              for (std::size_t p = 0; p < pairs; ++p) {
                mask &= s64[p];
              }
              bool all_opaque = (mask == 0xFF000000FF000000ULL);
              if (all_opaque && (row_pixels & 1U) != 0U) {
                all_opaque = (src_ptr[(row_pixels - 1U) * 4U + 3U] == 255U);
              }
              if (all_opaque) {
                std::memcpy(dst_ptr, src_ptr, row_pixels * 4U);
                continue;
              }
            }
            for (std::size_t px = 0; px < row_pixels; ++px) {
              const std::uint8_t* sp = src_ptr + px * 4;
              std::uint8_t* dp = dst_ptr + px * 4;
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
        }
      }
      continue;
    }

    // B1) 轴对齐缩放/平移（无旋转/错切）：预计算行列 Q8 定点双线性权重，消除逐像素浮点与 floor/lround，
    //     在保持完整 Premultiplied 双线性采样质量的同时大幅提升 CPU 兜底吞吐。
    if (m10 == 0.0F && m01 == 0.0F && m00 > 0.0F && m11 > 0.0F) {
      const float inv_sx = 1.0F / m00;
      const float inv_sy = 1.0F / m11;
      const auto sw_max = static_cast<std::int32_t>(source_width - 1U);
      const auto sh_max = static_cast<std::int32_t>(source_height - 1U);

      const std::int64_t x_begin =
          std::max<std::int64_t>(0, static_cast<std::int64_t>(std::floor(m00 * crop_x0 + tx)));
      const std::int64_t x_end = std::min<std::int64_t>(
          static_cast<std::int64_t>(output_width),
          static_cast<std::int64_t>(std::ceil(m00 * crop_x1 + tx)));
      const std::int64_t y_begin =
          std::max<std::int64_t>(0, static_cast<std::int64_t>(std::floor(m11 * crop_y0 + ty)));
      const std::int64_t y_end = std::min<std::int64_t>(
          static_cast<std::int64_t>(output_height),
          static_cast<std::int64_t>(std::ceil(m11 * crop_y1 + ty)));
      if (x_begin >= x_end || y_begin >= y_end) {
        continue;
      }

      struct AxisSample {
        std::uint32_t i0;
        std::uint32_t i1;
        std::uint32_t f;  // [0, 256]
      };
      const std::size_t span_w = static_cast<std::size_t>(x_end - x_begin);
      std::vector<AxisSample> x_samples(span_w);
      std::size_t valid_x_begin = span_w;
      std::size_t valid_x_end = 0;
      for (std::size_t i = 0; i < span_w; ++i) {
        const float sx = (static_cast<float>(x_begin + static_cast<std::int64_t>(i)) + 0.5F - tx) *
                         inv_sx;
        if (sx < crop_x0 || sx >= crop_x1) {
          x_samples[i] = {0U, 0U, 257U};
          continue;
        }
        if (valid_x_begin == span_w) valid_x_begin = i;
        valid_x_end = i + 1;
        const float u = std::clamp(sx - 0.5F, 0.0F, static_cast<float>(sw_max));
        const auto x0 = static_cast<std::int32_t>(u);
        const std::int32_t x1 = std::min(x0 + 1, sw_max);
        x_samples[i] = {static_cast<std::uint32_t>(x0), static_cast<std::uint32_t>(x1),
                        static_cast<std::uint32_t>((u - static_cast<float>(x0)) * 256.0F + 0.5F)};
      }
      if (valid_x_begin >= valid_x_end) {
        continue;
      }

      const bool fast_over = (layer.blend == hal::BlendMode::source_over && opacity_u8 == 255U);
      const std::uint32_t r_shift = source_is_rgba ? 0U : 16U;
      const std::uint32_t b_shift = source_is_rgba ? 16U : 0U;

      for (std::int64_t y = y_begin; y < y_end; ++y) {
        const float sy = (static_cast<float>(y) + 0.5F - ty) * inv_sy;
        if (sy < crop_y0 || sy >= crop_y1) {
          continue;
        }
        const float v = std::clamp(sy - 0.5F, 0.0F, static_cast<float>(sh_max));
        const auto y0 = static_cast<std::int32_t>(v);
        const std::int32_t y1 = std::min(y0 + 1, sh_max);
        const std::uint32_t fy =
            static_cast<std::uint32_t>((v - static_cast<float>(y0)) * 256.0F + 0.5F);
        const std::uint32_t ify = 256U - fy;

        const std::uint8_t* row0 = source_pixels + static_cast<std::size_t>(y0) * source_width * 4U;
        const std::uint8_t* row1 = source_pixels + static_cast<std::size_t>(y1) * source_width * 4U;
        const auto* row0_u32 = reinterpret_cast<const std::uint32_t*>(row0);
        const auto* row1_u32 = reinterpret_cast<const std::uint32_t*>(row1);
        std::uint8_t* dst_row =
            output_pixels + static_cast<std::size_t>(y) * output_width * 4U;
        auto* dst_u32 = reinterpret_cast<std::uint32_t*>(dst_row);

        for (std::size_t i = valid_x_begin; i < valid_x_end; ++i) {
          const AxisSample& xs = x_samples[i];
          if (xs.f > 256U) continue;
          const std::uint32_t fx = xs.f;
          const std::uint32_t ifx = 256U - fx;
          const std::uint32_t w00 = ifx * ify;
          const std::uint32_t w10 = fx * ify;
          const std::uint32_t w01 = ifx * fy;
          const std::uint32_t w11 = fx * fy;

          const std::uint32_t u00 = row0_u32[xs.i0];
          const std::uint32_t u10 = row0_u32[xs.i1];
          const std::uint32_t u01 = row1_u32[xs.i0];
          const std::uint32_t u11 = row1_u32[xs.i1];
          const std::size_t dst_x = static_cast<std::size_t>(x_begin + static_cast<std::int64_t>(i));

          // 全不透明快速路径（绝大多数视频帧）：仅 4 次 32-bit 读 + 1 次 32-bit 写。
          if (((u00 & u10 & u01 & u11) & 0xFF000000U) == 0xFF000000U) {
            const std::uint32_t b =
                (((u00 >> b_shift) & 0xFFU) * w00 + ((u10 >> b_shift) & 0xFFU) * w10 +
                 ((u01 >> b_shift) & 0xFFU) * w01 + ((u11 >> b_shift) & 0xFFU) * w11 + 32768U) >>
                16U;
            const std::uint32_t g =
                (((u00 >> 8U) & 0xFFU) * w00 + ((u10 >> 8U) & 0xFFU) * w10 +
                 ((u01 >> 8U) & 0xFFU) * w01 + ((u11 >> 8U) & 0xFFU) * w11 + 32768U) >>
                16U;
            const std::uint32_t r =
                (((u00 >> r_shift) & 0xFFU) * w00 + ((u10 >> r_shift) & 0xFFU) * w10 +
                 ((u01 >> r_shift) & 0xFFU) * w01 + ((u11 >> r_shift) & 0xFFU) * w11 + 32768U) >>
                16U;
            if (fast_over) {
              dst_u32[dst_x] = 0xFF000000U | (r << 16U) | (g << 8U) | b;
            } else {
              const float sp[4] = {static_cast<float>(b) * opacity, static_cast<float>(g) * opacity,
                                   static_cast<float>(r) * opacity, 255.0F * opacity};
              blend_premult_pixel_bgra(dst_row + dst_x * 4U, sp, layer.blend);
            }
            continue;
          }

          const std::uint8_t* p00 = row0 + static_cast<std::size_t>(xs.i0) * 4U;
          const std::uint8_t* p10 = row0 + static_cast<std::size_t>(xs.i1) * 4U;
          const std::uint8_t* p01 = row1 + static_cast<std::size_t>(xs.i0) * 4U;
          const std::uint8_t* p11 = row1 + static_cast<std::size_t>(xs.i1) * 4U;
          std::uint8_t* dp = dst_row + dst_x * 4U;

          float c00[4], c10[4], c01[4], c11[4];
          fetch_premult_bgra(p00, source_is_rgba, source_is_straight, c00);
          fetch_premult_bgra(p10, source_is_rgba, source_is_straight, c10);
          fetch_premult_bgra(p01, source_is_rgba, source_is_straight, c01);
          fetch_premult_bgra(p11, source_is_rgba, source_is_straight, c11);
          const float scale = opacity * (1.0F / 65536.0F);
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
          blend_premult_pixel_bgra(dp, sp, layer.blend);
        }
      }
      continue;
    }

    // B2) 完整 2D 仿射变换 + Premultiplied Alpha 双线性采样：
    // 先把源图四角投影到目标画布求紧凑包围盒，跳过画布空白区。
    const float sw = static_cast<float>(source_width);
    const float sh = static_cast<float>(source_height);
    const float cx[4] = {tx, m00 * sw + tx, m01 * sh + tx, m00 * sw + m01 * sh + tx};
    const float cy[4] = {ty, m10 * sw + ty, m11 * sh + ty, m10 * sw + m11 * sh + ty};
    const float min_x = std::min({cx[0], cx[1], cx[2], cx[3]});
    const float max_x = std::max({cx[0], cx[1], cx[2], cx[3]});
    const float min_y = std::min({cy[0], cy[1], cy[2], cy[3]});
    const float max_y = std::max({cy[0], cy[1], cy[2], cy[3]});

    const std::int64_t x_begin =
        std::max<std::int64_t>(0, static_cast<std::int64_t>(std::floor(min_x)));
    const std::int64_t x_end = std::min<std::int64_t>(
        static_cast<std::int64_t>(output_width), static_cast<std::int64_t>(std::ceil(max_x)));
    const std::int64_t y_begin =
        std::max<std::int64_t>(0, static_cast<std::int64_t>(std::floor(min_y)));
    const std::int64_t y_end = std::min<std::int64_t>(
        static_cast<std::int64_t>(output_height), static_cast<std::int64_t>(std::ceil(max_y)));
    if (x_begin >= x_end || y_begin >= y_end) {
      continue;
    }

    const float det = m00 * m11 - m01 * m10;
    const float inv_det = 1.0F / det;
    const float ia = m11 * inv_det;
    const float ib = -m01 * inv_det;
    const float ic = -m10 * inv_det;
    const float id = m00 * inv_det;

    const auto sw_max = static_cast<std::int32_t>(source_width - 1U);
    const auto sh_max = static_cast<std::int32_t>(source_height - 1U);

    for (std::int64_t y = y_begin; y < y_end; ++y) {
      const float dy = static_cast<float>(y) + 0.5F - ty;
      std::uint8_t* dst_row_bytes =
          output_pixels + static_cast<std::size_t>(y) * output_width * 4U;
      for (std::int64_t x = x_begin; x < x_end; ++x) {
        const float dx = static_cast<float>(x) + 0.5F - tx;
        const float sx = ia * dx + ib * dy;
        const float sy = ic * dx + id * dy;
        if (sx < crop_x0 || sx >= crop_x1 || sy < crop_y0 || sy >= crop_y1) {
          continue;
        }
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
            source_pixels + (static_cast<std::size_t>(y0) * source_width + static_cast<std::size_t>(x0)) * 4U;
        const std::uint8_t* p10 =
            source_pixels + (static_cast<std::size_t>(y0) * source_width + static_cast<std::size_t>(x1)) * 4U;
        const std::uint8_t* p01 =
            source_pixels + (static_cast<std::size_t>(y1) * source_width + static_cast<std::size_t>(x0)) * 4U;
        const std::uint8_t* p11 =
            source_pixels + (static_cast<std::size_t>(y1) * source_width + static_cast<std::size_t>(x1)) * 4U;

        float c00[4], c10[4], c01[4], c11[4];
        fetch_premult_bgra(p00, source_is_rgba, source_is_straight, c00);
        fetch_premult_bgra(p10, source_is_rgba, source_is_straight, c10);
        fetch_premult_bgra(p01, source_is_rgba, source_is_straight, c01);
        fetch_premult_bgra(p11, source_is_rgba, source_is_straight, c11);

        const float w00 = (1.0F - fx) * (1.0F - fy);
        const float w10 = fx * (1.0F - fy);
        const float w01 = (1.0F - fx) * fy;
        const float w11 = fx * fy;

        float sp[4];
        for (int ch = 0; ch < 4; ++ch) {
          sp[ch] = (c00[ch] * w00 + c10[ch] * w10 + c01[ch] * w01 + c11[ch] * w11) * opacity;
        }
        blend_premult_pixel_bgra(dst_row_bytes + static_cast<std::size_t>(x) * 4U, sp, layer.blend);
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
