// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 渲染 / 合成抽象接口（design: 渲染/合成接口与外部纹理互操作 · D14 fence · D17 纹理载荷）。
//
// 约束（全部来自 design）：
// 1. GPU 上下文由接口持有；渲染命令在渲染执行器上提交，接口层强制该执行器亲和。
// 2. 异步产物必须携带 fence 或完成信号（D14），不得只依赖命令入队；fence 与纹理放在
//    同一元数据结构体内一起流转与归还。
// 3. 纹理类载荷必须包装为元数据结构体（native texture + fence + 宽高/格式）：
//    池的 payload_size 置 0，几何信息从结构体读取（D17）。
// 4. 纹理池按 (kind, size, format) 建，禁止混池。
// 5. 外部平台纹理经导入接口进入渲染上下文，导入失败返回错误码，不抛异常；
//    平台不支持的路径由调用方显式降级为 CPU 上传。
// 6. 本层不包含任何平台 SDK 头文件；平台差异经能力查询暴露。

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/color_math.hpp"
#include "yacut/core/coroutine/task.hpp"
#include "yacut/core/cube_lut.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/executor/serial_executor.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/frame_ref.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/core/video_types.hpp"
#include "yacut/hal/media_info.hpp"

namespace yacut::hal {

using core::BlendMode;
using core::PixelFormat;

// 纹理载荷形态，构成池键的一部分。
enum class TextureKind : std::uint8_t {
  native_texture = 0,  // 平台 GPU 纹理（Metal / Vulkan / GL）
  platform_buffer,     // CVPixelBuffer / AHardwareBuffer 等自带引用计数的平台缓冲
  cpu_buffer,          // 测试与降级路径
};

// 纹理池键：一个池只服务一种 (kind, size, format)，禁止混池（D17）。
struct TextureDescriptor {
  TextureKind kind = TextureKind::native_texture;
  PixelFormat format = PixelFormat::rgba8;
  std::uint32_t width = 0;
  std::uint32_t height = 0;

  friend bool operator==(const TextureDescriptor&, const TextureDescriptor&) noexcept = default;
};

// 纹理类载荷的元数据结构体（D17）。
//
// 该结构体就是纹理池创建的真实载荷，因此 FrameRef::as<GpuTexture>() 可直接读取；
// fence 与纹理在同一结构体内，缓冲复用时一起归还，避免完成信号悬空（D14）。
struct GpuTexture {
  const void* native_texture = nullptr;    // 平台纹理句柄；cpu_buffer 形态下指向字节块
  std::uint64_t completion_fence = 0;      // 0 = 立即完成
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  PixelFormat format = PixelFormat::rgba8;
  TextureKind kind = TextureKind::native_texture;
  ColorInfo color;                         // 该表面的色彩描述；逐跳传递
};

// 后端纹理存储派生类（struct XxxTextureStorage : hal::GpuTexture）与 void* 载荷之间的类型安全转换：
// 池中统一存放基类子对象指针（Derived* → GpuTexture* → void*），使所有通用消费者
// FrameRef::as<GpuTexture>()（void* → GpuTexture*）严格同型无 UB，且后端可合法向下转型
// 并保留完整 C++ RAII（无需 standard-layout）。
template <class Derived>
void* to_texture_payload(Derived* storage) noexcept {
  static_assert(std::is_base_of_v<GpuTexture, Derived>,
                "Texture storage must publicly inherit from hal::GpuTexture");
  return static_cast<GpuTexture*>(storage);
}

template <class Derived>
Derived* texture_storage_cast(void* payload) noexcept {
  static_assert(std::is_base_of_v<GpuTexture, Derived>,
                "Texture storage must publicly inherit from hal::GpuTexture");
  return static_cast<Derived*>(static_cast<GpuTexture*>(payload));
}

template <class Derived>
const Derived* texture_storage_cast(const void* payload) noexcept {
  static_assert(std::is_base_of_v<GpuTexture, Derived>,
                "Texture storage must publicly inherit from hal::GpuTexture");
  return static_cast<const Derived*>(static_cast<const GpuTexture*>(payload));
}

// 外部平台纹理导入描述。
struct ExternalTexture {
  const void* native_handle = nullptr;     // CVPixelBufferRef / AHardwareBuffer* / 纹理 id
  TextureKind kind = TextureKind::platform_buffer;
  PixelFormat format = PixelFormat::nv12;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  ColorInfo color;                         // 源表面的色彩描述（HDR 导入必须填写）
  core::FrameRef owner;                    // 非空时由后端随导入帧持有，保证零拷贝源载荷存活
};

// 导入产物：帧视图与 fence 打包，二者同生命周期。
struct ImportedTexture {
  core::FrameRef frame;                    // payload 为 GpuTexture
  std::uint64_t completion_fence = 0;      // 0 = 立即完成
};

// Post-ODT 字幕叠加描述（docs/subtitle_and_font_design.md §7.1–7.2）：
// - 源纹理须为 Straight-Alpha sRGB8 + 线性 Alpha（RGBA8 或 BGRA8），支持 GPU/CPU FrameRef 或纯 CPU 像素指针；
// - 在视频 ODT 之后、TPDF 抖动 / YUV 打包 / 显示器 ICC 3D LUT 之前，于线性显示光下混合；
// - 物理目标矩形 {dst_x, dst_y, dst_width, dst_height} 位于目标输出画面坐标系内（dst_width/height 为 0 时按源尺寸）。
struct SubtitleOverlayDesc {
  core::FrameRef texture;                    // 可选：payload 为 hal::GpuTexture（native_texture 或 cpu_buffer）
  const std::uint8_t* cpu_pixels = nullptr;  // 可选：纯 CPU Straight-Alpha sRGB8+A 像素指针（texture 无效时使用）
  std::uint32_t src_width = 0;
  std::uint32_t src_height = 0;
  std::size_t src_stride = 0;                // 0 表示紧密排列（src_width * 4）
  PixelFormat format = PixelFormat::rgba8;   // 仅支持 rgba8 / bgra8
  std::int32_t dst_x = 0;
  std::int32_t dst_y = 0;
  std::uint32_t dst_width = 0;               // 0 表示等于源宽
  std::uint32_t dst_height = 0;              // 0 表示等于源高
  float reference_white_nits = core::color_math::kSdrReferenceWhiteNits;  // ITU-R BT.2408 默认 203 nits
  std::uint64_t generation = 0;              // 内容版本号（>0 时呈现器可复用已上传 GPU 纹理）

  bool valid() const noexcept {
    if (texture.valid()) {
      const auto* tex = texture.as<GpuTexture>();
      return tex != nullptr && tex->native_texture != nullptr && tex->width > 0 &&
             tex->height > 0 &&
             (tex->format == PixelFormat::rgba8 || tex->format == PixelFormat::bgra8);
    }
    return cpu_pixels != nullptr && src_width > 0 && src_height > 0 &&
           (format == PixelFormat::rgba8 || format == PixelFormat::bgra8);
  }

  std::uint32_t effective_src_width() const noexcept {
    if (texture.valid()) {
      if (const auto* tex = texture.as<GpuTexture>()) {
        return tex->width;
      }
    }
    return src_width;
  }

  std::uint32_t effective_src_height() const noexcept {
    if (texture.valid()) {
      if (const auto* tex = texture.as<GpuTexture>()) {
        return tex->height;
      }
    }
    return src_height;
  }

  PixelFormat effective_format() const noexcept {
    if (texture.valid()) {
      if (const auto* tex = texture.as<GpuTexture>()) {
        return tex->format;
      }
    }
    return format;
  }

  std::uint32_t effective_dst_width() const noexcept {
    return dst_width > 0 ? dst_width : effective_src_width();
  }

  std::uint32_t effective_dst_height() const noexcept {
    return dst_height > 0 ? dst_height : effective_src_height();
  }
};

// GPU→CPU 像素回读目标描述（供导出软编、截帧与非直通 Surface 共用）。
struct ReadbackTarget {
  std::uint8_t* data = nullptr;
  // 每行字节跨度；0 表示按目标格式紧密排列（bgra8/rgba8 为 width * 4，nv12 Y 平面为 width）。
  std::size_t stride = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  PixelFormat format = PixelFormat::bgra8;
  // 多平面目标（如 NV12 / P010 的 UV 平面）使用；单平面格式置 nullptr。
  std::uint8_t* uv_data = nullptr;
  // NV12 / P010 UV 平面每行字节跨度；0 表示紧密排列（NV12: ((w+1)/2)*2，P010: ((w+1)/2)*4）。
  std::size_t uv_stride = 0;
  // 目标色彩描述（GPU 回读转换如 rgba16f → bgra8 / nv12 / p010 时决定 OETF、YUV 矩阵与量化范围）。
  ColorInfo output_color{};
  // 可选输出色彩管理 3D LUT（ACES 2.0 ODT / Display View / 外部 .cube）；非空时取代默认 OETF/色域映射。
  std::shared_ptr<const core::BakedColorLut3D> color_lut = nullptr;
  // 为 true 且源纹理为 Premultiplied Alpha 时，在回读（线性光或 8-bit）阶段显式反解为 Straight Alpha
  // （用于 ProRes 4444 / VP9 Alpha / HEVC Alpha 透明视频导出，默认 false 保持工作空间语义）。
  bool unpremultiply_alpha = false;
  // 可选 Post-ODT 字幕叠加描述（非空且有效时，在 ODT 之后、TPDF 抖动/YUV 打包之前于线性显示光下混合）。
  const SubtitleOverlayDesc* subtitle_overlay = nullptr;
};

// GPU 上下文：渲染执行器、纹理池与外部纹理导入的归属者。
//
// 线程模型：
// - texture_pool() / import_texture() 由渲染节点在 executor() 上单线程访问；
// - wait_cpu() 与 readback() 保证跨线程安全，可在导出/截帧/呈现线程直接调用。
class IGpuContext {
 public:
  IGpuContext() = default;
  IGpuContext(const IGpuContext&) = delete;
  IGpuContext& operator=(const IGpuContext&) = delete;
  virtual ~IGpuContext() = default;

  // 渲染命令执行器：节点协程的恢复必须绑定到此执行器（接口层强制亲和）。
  virtual core::SerialExecutor& executor() noexcept = 0;

  // 按池键取纹理池；同一 (kind, size, format) 必须返回同一个池。
  // 池的生命周期由上下文持有，不随帧创建或销毁。
  virtual core::FrameBufferPool& texture_pool(const TextureDescriptor& descriptor) = 0;

  // 导入外部平台纹理；不支持的路径返回错误码，由调用方降级。
  virtual core::Expected<ImportedTexture> import_texture(const ExternalTexture& external) = 0;

  // 当前 GPU 上下文是否支持 TextureKind::platform_buffer 零拷贝外部显存导入
  // （Apple CVPixelBuffer / Windows D3D11 NT Handle / Linux DMA-BUF）。
  virtual bool supports_platform_buffer_import() const noexcept { return false; }

  // 等待某帧的上游 GPU 工作完成（CPU 侧阻塞），供非直通呈现/回读等必须读到最终像素的路径调用。
  // 异步后端（Vulkan / Metal）实现为等待 timeline 到达 sync.seq；
  // 同步后端（CPU / Mock）载荷天然就绪，默认实现直接返回 true。
  virtual bool wait_cpu(core::FrameSync /*sync*/) { return true; }

  // 可选零拷贝硬件导出路径：将 GPU 渲染纹理在 GPU 侧直接转码写入平台硬件缓冲
  // （如 Apple IOSurface-backed CVPixelBuffer / Windows D3D11 / Linux DMA-BUF），
  // 返回 kind == TextureKind::platform_buffer 的帧供硬件编码器零 CPU 拷贝直吞；
  // 可选传入 output_color_lut（如 ACES 2.0 / .cube ODT 3D LUT）在转码前直接应用；
  // 不支持时返回 unsupported_format，调用方无感降级到 readback()。
  virtual core::Expected<core::FrameRef> export_platform_buffer(
      const core::FrameRef& /*frame*/, PixelFormat /*format*/, const ColorInfo& /*output_color*/,
      const std::shared_ptr<const core::BakedColorLut3D>& /*output_color_lut*/ = nullptr,
      const SubtitleOverlayDesc* /*subtitle_overlay*/ = nullptr) {
    return core::ErrorCode::unsupported_format;
  }

  // 跨线程安全的等尺寸像素回读原语（支持 BGRA8 / RGBA8，原生兼容 cpu_buffer 透传）。
  // GPU 后端覆写此方法处理 native_texture，并在遇 cpu_buffer 时委托基类实现。
  virtual core::Status readback(const core::FrameRef& frame, const ReadbackTarget& target) {
    if (!frame.valid() || target.data == nullptr || target.width == 0 || target.height == 0) {
      return core::ErrorCode::invalid_argument;
    }
    if (target.format != PixelFormat::bgra8 && target.format != PixelFormat::rgba8) {
      return core::ErrorCode::unsupported_format;
    }
    const auto* tex = frame.as<GpuTexture>();
    if (tex == nullptr || tex->native_texture == nullptr || tex->width != target.width ||
        tex->height != target.height) {
      return core::ErrorCode::invalid_argument;
    }
    if (tex->kind != TextureKind::cpu_buffer ||
        (tex->format != PixelFormat::bgra8 && tex->format != PixelFormat::rgba8)) {
      return core::ErrorCode::unsupported_format;
    }
    const core::FrameSync sync = frame.sync();
    if (!sync.ready() && !wait_cpu(sync)) {
      return core::ErrorCode::render_failed;
    }
    const std::size_t row_bytes = static_cast<std::size_t>(target.width) * 4U;
    const std::size_t dst_stride = target.stride == 0 ? row_bytes : target.stride;
    if (dst_stride < row_bytes) {
      return core::ErrorCode::invalid_argument;
    }
    const auto* src = static_cast<const std::uint8_t*>(tex->native_texture);
    const bool swap_rb = (tex->format != target.format);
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
    if (!apply_lut && !apply_sub && !swap_rb && dst_stride == row_bytes) {
      std::memcpy(target.data, src, row_bytes * target.height);
      return {};
    }
    const bool src_is_rgba = (tex->format == PixelFormat::rgba8);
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
    const float sub_white = apply_sub ? sub->reference_white_nits : core::color_math::kSdrReferenceWhiteNits;
    for (std::uint32_t y = 0; y < target.height; ++y) {
      const std::uint8_t* src_row = src + static_cast<std::size_t>(y) * row_bytes;
      std::uint8_t* dst_row = target.data + static_cast<std::size_t>(y) * dst_stride;
      if (!apply_lut && !apply_sub && !swap_rb) {
        std::memcpy(dst_row, src_row, row_bytes);
      } else if (!apply_lut && !apply_sub) {
        for (std::uint32_t x = 0; x < target.width; ++x) {
          dst_row[x * 4U + 0] = src_row[x * 4U + 2];
          dst_row[x * 4U + 1] = src_row[x * 4U + 1];
          dst_row[x * 4U + 2] = src_row[x * 4U + 0];
          dst_row[x * 4U + 3] = src_row[x * 4U + 3];
        }
      } else {
        for (std::uint32_t x = 0; x < target.width; ++x) {
          float r = static_cast<float>(src_row[x * 4U + (src_is_rgba ? 0U : 2U)]) / 255.0F;
          float g = static_cast<float>(src_row[x * 4U + 1U]) / 255.0F;
          float b = static_cast<float>(src_row[x * 4U + (src_is_rgba ? 2U : 0U)]) / 255.0F;
          float a = static_cast<float>(src_row[x * 4U + 3U]) / 255.0F;
          if (apply_lut) {
            const auto mapped = target.color_lut->evaluate(r, g, b);
            r = std::clamp(mapped[0], 0.0F, 1.0F);
            g = std::clamp(mapped[1], 0.0F, 1.0F);
            b = std::clamp(mapped[2], 0.0F, 1.0F);
          }
          if (apply_sub && sub_dw > 0 && sub_dh > 0) {
            const std::int32_t rx = static_cast<std::int32_t>(x) - sub_dx;
            const std::int32_t ry = static_cast<std::int32_t>(y) - sub_dy;
            if (rx >= 0 && ry >= 0 && static_cast<std::uint32_t>(rx) < sub_dw &&
                static_cast<std::uint32_t>(ry) < sub_dh) {
              const std::uint32_t sx = std::min<std::uint32_t>(
                  static_cast<std::uint32_t>((static_cast<std::uint64_t>(rx) * sub_src_w) / sub_dw),
                  sub_src_w - 1U);
              const std::uint32_t sy = std::min<std::uint32_t>(
                  static_cast<std::uint32_t>((static_cast<std::uint64_t>(ry) * sub_src_h) / sub_dh),
                  sub_src_h - 1U);
              const std::uint8_t* sp = sub_pixels + static_cast<std::size_t>(sy) * sub_src_stride +
                                       static_cast<std::size_t>(sx) * 4U;
              const float sa = static_cast<float>(sp[3]) / 255.0F;
              if (sa > 0.0F) {
                const std::array<float, 3> s_rgb = {
                    static_cast<float>(sp[sub_is_rgba ? 0U : 2U]) / 255.0F,
                    static_cast<float>(sp[1U]) / 255.0F,
                    static_cast<float>(sp[sub_is_rgba ? 2U : 0U]) / 255.0F,
                };
                const auto out = core::color_math::composite_subtitle_post_odt(
                    {r, g, b}, a, s_rgb, sa, dst_tf, dst_prim, sub_white,
                    target.unpremultiply_alpha);
                r = out[0];
                g = out[1];
                b = out[2];
                a = target.unpremultiply_alpha ? out[3] : a;
              }
            }
          }
          const auto ru = static_cast<std::uint8_t>(std::lround(std::clamp(r, 0.0F, 1.0F) * 255.0F));
          const auto gu = static_cast<std::uint8_t>(std::lround(std::clamp(g, 0.0F, 1.0F) * 255.0F));
          const auto bu = static_cast<std::uint8_t>(std::lround(std::clamp(b, 0.0F, 1.0F) * 255.0F));
          const auto au = static_cast<std::uint8_t>(std::lround(std::clamp(a, 0.0F, 1.0F) * 255.0F));
          dst_row[x * 4U + 0] = dst_is_bgra ? bu : ru;
          dst_row[x * 4U + 1] = gu;
          dst_row[x * 4U + 2] = dst_is_bgra ? ru : bu;
          dst_row[x * 4U + 3] = au;
        }
      }
    }
    return {};
  }
};

// 渲染能力描述（图编译期经能力工厂查询）。
struct RendererCapabilities {
  std::uint32_t max_texture_width = 0;
  std::uint32_t max_texture_height = 0;
  std::uint32_t max_layer_count = 0;
  // 后端静态持有，不分配内存。
  std::span<const PixelFormat> supported_output_formats;
  // 支持的传递函数：决定该后端能否输出 HDR。
  std::span<const TransferFunction> supported_transfer_functions;
};

// 合成输入层。
struct RenderLayer {
  core::FrameRef texture;  // payload 为 GpuTexture；无效帧表示该层本帧无素材
  // 列主序 4x4 变换（默认单位矩阵）。变换由节点计算，渲染器只做应用。
  std::array<float, 16> transform = {1.0F, 0.0F, 0.0F, 0.0F,
                                     0.0F, 1.0F, 0.0F, 0.0F,
                                     0.0F, 0.0F, 1.0F, 0.0F,
                                     0.0F, 0.0F, 0.0F, 1.0F};
  float opacity = 1.0F;
  BlendMode blend = BlendMode::source_over;
  // 源纹理归一化可见 UV 矩形 [u0, v0, u1, v1] = [crop_left, crop_top, 1 - crop_right, 1 - crop_bottom]。
  // 默认 {0, 0, 1, 1} 全画幅不裁剪；裁切仅限定源纹理可见区域，不自动重拉伸。
  std::array<float, 4> crop_rect = {0.0F, 0.0F, 1.0F, 1.0F};
};

// 一次合成请求：图层按数组顺序从下到上叠加。
struct RenderRequest {
  std::span<const RenderLayer> layers;
  // 本帧输出目标：尺寸/格式/纹理形态由请求方决定，后端不持有会话级默认值。
  // 必填：width 或 height 为 0 视为非法请求，后端返回 invalid_argument。
  // 格式与纹理形态超出后端能力时返回 unsupported_format。
  TextureDescriptor output;
  // 输出色彩描述；HDR 合成必须显式声明，后端不支持时返回 unsupported_format。
  ColorInfo output_color;
  std::chrono::nanoseconds pts{0};  // 呈现时间戳
  std::uint64_t epoch = 0;          // 时间线代次，代次失效时后端应提前放弃
  // 为 true 时画布清空为透明 (0,0,0,0)（用于嵌套合成 / 透明画布输出）；默认 false 清空为不透明黑 (0,0,0,1)。
  bool clear_transparent = false;
};

// 合成输出。
struct RenderResult {
  core::FrameRef frame;                       // 输出纹理，payload 为 GpuTexture
  std::uint64_t completion_fence = 0;         // 0 = 立即完成
  std::chrono::nanoseconds render_latency{0}; // 从提交到输出就绪
};

// 单轨色彩转换与展示朝向归一化请求。
// 将上传后的原始纹理（8-bit / 10-bit YUV/YUVA/NV12/P010 / BGRA8 / RGBA8）经硬件双线性色度上采样、
// Range/Matrix、PQ/HLG EOTF + BT.2390 HDR→SDR 色调映射、线性光 Primaries 3×3 以及可选 SAR/翻转/旋转
// 归一化为统一工作空间纹理。
struct ColorConvertRequest {
  core::FrameRef input;  // payload 为 GpuTexture
  std::uint32_t output_width = 0;
  std::uint32_t output_height = 0;
  PixelFormat output_format = PixelFormat::bgra8;
  ColorInfo output_color;
  std::optional<HdrStaticMetadata> hdr_metadata;  // HDR10 静态元数据（可选，缺省按 1000 nits 映射）
  int rotation_cw = 0;        // 0 / 90 / 180 / 270
  bool flip_horizontal = false;
  // 为 true 且输出为 rgba16f 线性工作空间时，HDR（PQ/HLG）源直接解码为线性绝对亮度（nits/203），
  // 不做 BT.2390 压缩与 [0,1] 截断，供 BT.2020 HDR 线性合成与 10-bit HDR 导出闭环使用。
  bool preserve_hdr_linear = false;
  // 可选输入色彩管理 3D LUT（如 OCIO v2 烘焙的 ACES 2.0 IDT）；非空时由 GPU 3D 纹理硬件三线性查表执行。
  std::shared_ptr<const core::BakedColorLut3D> color_lut = nullptr;
};

// 单轨色彩转换渲染器（由支持 GPU 加速的 IRenderer 可选暴露）。
// 与 ICompositorRenderer 同族：两者都是"某种渲染能力"，动作统一为 render()。
// 约束：与所属 IRenderer 共享同一 IGpuContext 与执行器亲和。
class IColorConvertRenderer {
 public:
  IColorConvertRenderer() = default;
  IColorConvertRenderer(const IColorConvertRenderer&) = delete;
  IColorConvertRenderer& operator=(const IColorConvertRenderer&) = delete;
  virtual ~IColorConvertRenderer() = default;

  virtual bool supports_input(PixelFormat format) const noexcept = 0;

  virtual core::Task<core::Expected<RenderResult>> render(const ColorConvertRequest& request,
                                                          const core::VideoToken& token) = 0;
};

// 自定义着色器程序句柄（单调递增整数 ID；0 表示无效句柄）。
using ShaderProgramHandle = std::uint64_t;
inline constexpr ShaderProgramHandle kInvalidShaderProgram = 0;

// 自定义着色器纹理采样过滤模式。
enum class SamplerFilter : std::uint8_t {
  linear = 0,
  nearest,
};

// 自定义着色器纹理采样寻址模式。
enum class SamplerAddress : std::uint8_t {
  clamp_to_edge = 0,
  repeat,
  mirrored_repeat,
};

// 包内静态图片素材上传时的色彩处理模式。
enum class StaticTextureColorMode : std::uint8_t {
  data = 0,       // 噪声图/遮罩/置换图等数学数据纹理：保留原始数值，不做 sRGB/色域转换
  working_color,  // 光斑/贴图等视觉素材：按源 sRGB 转换到目标工作空间
};

// 引擎内置 1x1 占位纹理类型（供多 Pass 条件短路时安全绑定）。
enum class BuiltinTextureKind : std::uint8_t {
  black = 0,    // 不透明黑 (0, 0, 0, 1)
  white,        // 不透明白 (1, 1, 1, 1)
  transparent,  // 全透明   (0, 0, 0, 0)
};

// 自定义片段着色器管线加载描述。
struct ShaderProgramDesc {
  std::string cache_key;                          // 通常为 "<package_sha256>:<pass_name>"
  std::span<const std::byte> vulkan_spv;          // Vulkan 必填（SPIR-V 字节码，入口固定 "main"）
  std::span<const std::byte> metal_lib;           // Apple 优先（匹配当前 SDK 的预编译 .metallib）
  std::string_view metal_msl;                     // Apple 回退（SPIRV-Cross 离线转译的 MSL 源码）
  std::string_view entry_point = "frag_main";     // Metal 片段入口名（Vulkan 固定 "main"）
  std::uint32_t ubo_binding = 0;                  // std140 UBO 绑定槽位（默认 0）
  std::uint32_t ubo_size_bytes = 0;               // UBO 字节大小（0 表示不使用 UBO）
  std::vector<std::uint32_t> texture_bindings;    // 纹理绑定槽位表（用于 Vulkan 构建 VkDescriptorSetLayout）
  PixelFormat output_format = PixelFormat::rgba16f;
};

// 包内只读静态图片纹理上传描述。
struct StaticTextureDesc {
  std::span<const std::uint8_t> rgba8_pixels;     // 解码后的紧密排列 RGBA8 像素（size == width * height * 4）
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  StaticTextureColorMode color_mode = StaticTextureColorMode::data;
  ColorInfo target_working_color;                 // color_mode == working_color 时生效
};

// 单路着色器纹理槽位绑定。
struct ShaderTextureBinding {
  std::uint32_t binding = 0;
  core::FrameRef texture;                         // payload 为 hal::GpuTexture
  SamplerFilter filter = SamplerFilter::linear;
  SamplerAddress address = SamplerAddress::clamp_to_edge;
};

// 一次自定义着色器全屏绘制请求。
struct CustomShaderRequest {
  ShaderProgramHandle program = kInvalidShaderProgram;
  std::span<const ShaderTextureBinding> textures;
  std::span<const std::byte> uniform_bytes;       // 按 manifest.uniform_buffer 打包好的 std140 字节块
  TextureDescriptor output;
  ColorInfo output_color;
  std::chrono::nanoseconds pts{0};
  std::uint64_t epoch = 0;
};

// 自定义片段着色器渲染器（由支持 GPU 加速的 IRenderer 可选暴露）。
//
// 生命周期与所有权约束：
// - ShaderProgramHandle 为值类型单调整数 ID，底层管线对象（MTLRenderPipelineState /
//   VkPipeline + VkDescriptorSetLayout）全部由实现类内部表持有，并在渲染器析构（早于底层
//   GPU Device 释放）时统一清理；IRenderer::reset_pools() 仅清理纹理池，不销毁已加载的管线。
// - 跨端硬契约（docs/effect_package_design.md 4.3 节）：
//   * 内置全屏三角形顶点着色器，向片段着色器输出 location 0 的 vec2 v_uv，UV 原点统一为左上角 (0, 0)、右下角 (1, 1)；
//   * UBO 绑定到 ubo_binding（默认 0），纹理绑定到各 binding 槽位（Metal texture(k)+sampler(k)，Vulkan set=0 binding=k）。
// - 与所属 IRenderer 共享同一 IGpuContext 与执行器亲和。
class ICustomShaderRenderer {
 public:
  ICustomShaderRenderer() = default;
  ICustomShaderRenderer(const ICustomShaderRenderer&) = delete;
  ICustomShaderRenderer& operator=(const ICustomShaderRenderer&) = delete;
  virtual ~ICustomShaderRenderer() = default;

  // 编译/加载自定义片段着色器管线并返回非零句柄；失败返回错误码。
  virtual core::Expected<ShaderProgramHandle> load_program(const ShaderProgramDesc& desc) = 0;

  // 卸载已加载的着色器管线；传入 kInvalidShaderProgram 或未知句柄为空操作。
  virtual void unload_program(ShaderProgramHandle handle) noexcept = 0;

  // 上传包内只读静态图片素材为 GPU 纹理（返回 payload 为 hal::GpuTexture 的 FrameRef）。
  virtual core::Expected<core::FrameRef> upload_static_texture(const StaticTextureDesc& desc) = 0;

  // 获取 1x1 内置只读占位纹理（black=(0,0,0,1)、white=(1,1,1,1)、transparent=(0,0,0,0)）。
  // 返回 payload 为 hal::GpuTexture 的 FrameRef；实现可按 kind 懒创建并缓存。
  virtual core::Expected<core::FrameRef> builtin_texture(BuiltinTextureKind kind) = 0;

  // 提交一次全屏自定义着色器绘制，异步产出输出纹理。
  // token 携带 epoch 与 CancelView，后端应在提交边界检查 token.cancelled()，代次失效时提前放弃。
  virtual core::Task<core::Expected<RenderResult>> render(const CustomShaderRequest& request,
                                                          const core::VideoToken& token) = 0;
};

// 多轨合成渲染接口（具备合成能力的后端必须实现）。
//
// 生命周期：
//   1. 构造 → query_capabilities()
//   2. 循环：render(request, token) × N —— 输出尺寸/格式随请求变化，无会话级状态
//   3. 析构：后端清理上下文与池
class ICompositorRenderer {
 public:
  ICompositorRenderer() = default;
  ICompositorRenderer(const ICompositorRenderer&) = delete;
  ICompositorRenderer& operator=(const ICompositorRenderer&) = delete;
  virtual ~ICompositorRenderer() = default;

  virtual RendererCapabilities query_capabilities() const noexcept = 0;

  // 提交一次合成，异步产出输出纹理。输出形态由 request.output / request.output_color 给出。
  // token 携带 epoch 与 CancelView，后端应在提交/回读边界检查 token.cancelled()，
  // 代次失效时提前放弃，避免为过期帧提交 GPU 工作。
  virtual core::Task<core::Expected<RenderResult>> render(const RenderRequest& request,
                                                          const core::VideoToken& token) = 0;

  // 当前合成延迟估计（最近一次 render 的提交到输出就绪耗时）。
  virtual std::chrono::nanoseconds latency() const noexcept = 0;
};

// 渲染器 HAL 入口：只负责按功能取用后端能力，本身不承载任何具体渲染语义。
// - context()：各能力共用的 GPU 上下文（纹理池、导入、执行器亲和）；
// - compositor_renderer()：多轨合成能力，所有渲染后端都必须提供；
// - color_convert_renderer()：单轨色彩转换能力，可选（CPU / Mock 返回 nullptr）；
// - custom_shader_renderer()：自定义片段着色器能力，可选（CPU / Mock 返回 nullptr）。
class IRenderer {
 public:
  IRenderer() = default;
  IRenderer(const IRenderer&) = delete;
  IRenderer& operator=(const IRenderer&) = delete;
  virtual ~IRenderer() = default;

  // 接口持有的 GPU 上下文（纹理池、导入、执行器亲和）。
  virtual IGpuContext& context() noexcept = 0;

  // 多轨合成能力；所有渲染后端都必须提供。
  virtual ICompositorRenderer* compositor_renderer() noexcept = 0;

  // 单轨色彩转换能力；CPU / Mock 渲染器返回 nullptr。
  virtual IColorConvertRenderer* color_convert_renderer() noexcept { return nullptr; }

  // 自定义片段着色器能力（.yafx 特效/转场包）；CPU / Mock 渲染器返回 nullptr。
  virtual ICustomShaderRenderer* custom_shader_renderer() noexcept { return nullptr; }

  // 彻底释放图后调用：排空在途 GPU 命令并清理纹理池，释放池内持有的上游引用。
  virtual void reset_pools() noexcept {}
};

// 将任意 IRenderer 包装为 core::Backend，供平台后端注册到 BackendRegistry，
// 使 YACutEditor 无需直接依赖平台 GPU 头文件即可按能力探测懒创建离屏渲染器。
class RendererBackend final : public core::Backend {
 public:
  RendererBackend(std::string name, std::shared_ptr<IRenderer> renderer)
      : name_(std::move(name)), renderer_(std::move(renderer)) {}

  core::BackendKind kind() const noexcept override { return core::BackendKind::renderer; }
  std::string_view name() const noexcept override { return name_; }

  IRenderer* renderer() noexcept { return renderer_.get(); }
  const IRenderer* renderer() const noexcept { return renderer_.get(); }
  std::shared_ptr<IRenderer> take_renderer() noexcept { return std::move(renderer_); }

 private:
  std::string name_;
  std::shared_ptr<IRenderer> renderer_;
};

}  // namespace yacut::hal
