// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/hal/mock/mock_renderer.hpp"

#include <array>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

namespace yacut::hal {

namespace {

struct MockTexture {
  GpuTexture texture;
  core::FrameRef owner;
};

// mock 纹理池的 traits：首成员就是 GpuTexture 元数据结构体（D17）。
// payload_size 置 0：几何与格式从结构体读取，不按字节长度计算。
core::BufferTraits texture_traits(const TextureDescriptor& descriptor) {
  core::BufferTraits traits;
  traits.create = [descriptor]() -> void* {
    auto* storage = new MockTexture{};
    storage->texture.width = descriptor.width;
    storage->texture.height = descriptor.height;
    storage->texture.format = descriptor.format;
    storage->texture.kind = descriptor.kind;
    return storage;
  };
  traits.destroy = [](void* payload) { delete static_cast<MockTexture*>(payload); };
  traits.reset = [](void* payload) {
    auto* storage = static_cast<MockTexture*>(payload);
    storage->texture.native_texture = nullptr;
    storage->owner.reset();
  };
  traits.payload_size = 0;
  return traits;
}

constexpr std::uint32_t kMockMaxTextureSize = 4096;
constexpr std::uint32_t kMockMaxLayers = 8;

// mock 可产出的输出格式：含 10bit RGB，用于验证 HDR 合成路径的格式通道。
// rgba16f / p010 / p210 / p410 是已知格式但 mock 不提供，render 会显式拒绝。
constexpr std::array<PixelFormat, 4> kMockOutputFormats{
    PixelFormat::rgba8,
    PixelFormat::bgra8,
    PixelFormat::nv12,
    PixelFormat::rgb10a2,
};

// mock 支持的传递函数：SDR + 两种 HDR 传递函数。
constexpr std::array<TransferFunction, 3> kMockTransferFunctions{
    TransferFunction::sdr,
    TransferFunction::pq,
    TransferFunction::hlg,
};

template <typename T, std::size_t N>
bool contains(const std::array<T, N>& values, T value) noexcept {
  for (const T& candidate : values) {
    if (candidate == value) return true;
  }
  return false;
}

}  // namespace

// ─── MockGpuContext ───

core::SerialExecutor& MockGpuContext::executor() noexcept { return strand_; }

core::FrameBufferPool& MockGpuContext::texture_pool(const TextureDescriptor& descriptor) {
  for (Entry& entry : pools_) {
    if (entry.descriptor == descriptor) return *entry.pool;
  }
  pools_.push_back(Entry{descriptor,
                         std::make_unique<core::FrameBufferPool>(texture_traits(descriptor))});
  return *pools_.back().pool;
}

core::Expected<ImportedTexture> MockGpuContext::import_texture(const ExternalTexture& external) {
  if (external.native_handle == nullptr) {
    return core::ErrorCode::invalid_argument;
  }
  if (external.width == 0 || external.height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  // mock 不支持把 CPU 缓冲导入为 GPU 纹理：调用方应显式降级为上传路径。
  if (external.kind == TextureKind::cpu_buffer) {
    return core::ErrorCode::unsupported_format;
  }

  const TextureDescriptor descriptor{external.kind, external.format, external.width,
                                     external.height};
  core::BufferHandle handle = texture_pool(descriptor).acquire();
  if (!handle.valid()) {
    return core::ErrorCode::render_failed;
  }
  if (auto* storage = handle.as<MockTexture>(); storage != nullptr) {
    storage->texture.native_texture = external.native_handle;
    storage->texture.completion_fence = 0;  // mock：立即完成
    // 导入保持源表面的色彩描述，下游据此判定是否走 HDR 转换。
    storage->texture.color = external.color;
    storage->owner = external.owner;
  }

  ImportedTexture imported;
  imported.frame = core::FrameRef(std::move(handle));
  imported.completion_fence = 0;
  return imported;
}

// ─── MockRenderer ───

// mock 渲染器：不执行真实合成，只产出元信息正确的占位纹理与「立即完成」fence，
// 并记录每次请求供测试断言图层顺序与参数。
MockRenderer::MockRenderer(std::chrono::nanoseconds fixed_latency)
    : fixed_latency_(fixed_latency) {}

RendererCapabilities MockRenderer::query_capabilities() const noexcept {
  return RendererCapabilities{
      .max_texture_width = kMockMaxTextureSize,
      .max_texture_height = kMockMaxTextureSize,
      .max_layer_count = kMockMaxLayers,
      .supported_output_formats =
          std::span<const PixelFormat>(kMockOutputFormats.data(), kMockOutputFormats.size()),
      .supported_transfer_functions = std::span<const TransferFunction>(
          kMockTransferFunctions.data(), kMockTransferFunctions.size()),
  };
}

core::Task<core::Expected<RenderResult>> MockRenderer::render(const RenderRequest& request,
                                                              const core::VideoToken& /*token*/) {
  if (pending_failure_ != core::ErrorCode::none) {
    const core::ErrorCode error = pending_failure_;
    pending_failure_ = core::ErrorCode::none;
    co_return core::Expected<RenderResult>(error);
  }
  if (request.layers.size() > kMockMaxLayers) {
    co_return core::Expected<RenderResult>(core::ErrorCode::invalid_argument);
  }
  // 输出形态完全由请求决定，本次校验取代此前的会话级 configure。
  const TextureDescriptor out_desc = request.output;
  if (out_desc.width == 0 || out_desc.height == 0 ||
      out_desc.format == PixelFormat::unknown) {
    co_return core::Expected<RenderResult>(core::ErrorCode::invalid_argument);
  }
  // 已知但 mock 不产出的输出格式：显式报错，调用方据能力查询降级。
  if (!contains(kMockOutputFormats, out_desc.format)) {
    co_return core::Expected<RenderResult>(core::ErrorCode::unsupported_format);
  }
  // unspecified 交给后端决定；显式指定的传递函数必须在能力范围内。
  if (request.output_color.transfer != TransferFunction::unspecified &&
      !contains(kMockTransferFunctions, request.output_color.transfer)) {
    co_return core::Expected<RenderResult>(core::ErrorCode::unsupported_format);
  }

  MockRenderCall call;
  call.layers.assign(request.layers.begin(), request.layers.end());
  call.pts = request.pts;
  call.epoch = request.epoch;
  call.render_latency = fixed_latency_;
  calls_.push_back(std::move(call));

  // 输出纹理从按池键建立的池中取；不同 (kind,size,format) 永远不会混池。
  core::BufferHandle handle = context_.texture_pool(out_desc).acquire();
  if (!handle.valid()) {
    co_return core::Expected<RenderResult>(core::ErrorCode::render_failed);
  }
  // 色彩不属于池键，取到纹理后按本次请求回填，确保每个输出表面自带色彩描述。
  if (auto* texture = handle.as<GpuTexture>(); texture != nullptr) {
    texture->color = request.output_color;
  }

  RenderResult result;
  result.frame = core::FrameRef(std::move(handle));
  result.completion_fence = 0;  // mock：立即完成
  result.render_latency = fixed_latency_;
  co_return result;
}

std::chrono::nanoseconds MockRenderer::latency() const noexcept { return fixed_latency_; }

IGpuContext& MockRenderer::context() noexcept { return context_; }

MockRenderer* mock_renderer(IRenderer& renderer) noexcept {
  return dynamic_cast<MockRenderer*>(&renderer);
}

// 工厂函数：给测试与平台后端链接点。
std::unique_ptr<IRenderer> yacut_hal_create_mock_renderer(
    std::chrono::nanoseconds fixed_latency) {
  return std::make_unique<MockRenderer>(fixed_latency);
}

}  // namespace yacut::hal
