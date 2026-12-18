// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Custom Shader Renderer：.yafx 自定义片段着色器管线管理、静态素材上传与全屏三角形绘制。
//
// 职责：
// - load_program / unload_program：校验 SPIR-V 头部，按 (cache_key, output_format) 去重缓存，
//   动态构建 VkDescriptorSetLayout（UBO + N 个 COMBINED_IMAGE_SAMPLER）、VkPipelineLayout 与
//   图形管线（内置 3 顶点全屏三角形顶点着色器 + 自定义片元着色器，关闭混合直接覆写目标）；
// - upload_static_texture / builtin_texture：经 staging buffer 上传只读 RGBA8 纹理（区分
//   data 线性数值与 working_color 线性工作空间硬件 sRGB 解码），懒缓存 1x1 占位纹理；
// - render：在 GPU SerialExecutor 上执行，从可重置命令槽的 VkDescriptorPool 分配描述符集、
//   写入每槽持久映射 UBO 与采样器绑定、提交全屏绘制并接入 timeline semaphore 依赖链。

#include "yacut/platform/vulkan/vulkan_renderer_internal.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/callback_awaiter.hpp"
#include "yacut/core/executor/executor.hpp"

// 由 glslangValidator (--target-env vulkan1.1 --target-env spirv1.3) 在构建期生成的全屏三角形顶点着色器。
#include "custom_fullscreen_vert_spv.hpp"

namespace yacut::platform::vulkan {
namespace {

constexpr std::uint32_t kSpirvMagic = 0x07230203U;
constexpr std::size_t kSpirvMinBytes = 5U * sizeof(std::uint32_t);
constexpr std::uint32_t kMaxCustomUboBytes = 16384U;
constexpr std::size_t kMaxCustomTextureBindings = 16U;
constexpr std::size_t kSamplerCount = 6U;
constexpr std::size_t kBuiltinTextureCount = 3U;

constexpr bool is_supported_output_format(hal::PixelFormat fmt) noexcept {
  return fmt == hal::PixelFormat::bgra8 || fmt == hal::PixelFormat::rgba8 ||
         fmt == hal::PixelFormat::rgba16f;
}

constexpr std::size_t sampler_index(hal::SamplerFilter filter,
                                    hal::SamplerAddress address) noexcept {
  const std::size_t f = (filter == hal::SamplerFilter::nearest) ? 1U : 0U;
  std::size_t a = 0U;
  switch (address) {
    case hal::SamplerAddress::clamp_to_edge:
      a = 0U;
      break;
    case hal::SamplerAddress::repeat:
      a = 1U;
      break;
    case hal::SamplerAddress::mirrored_repeat:
      a = 2U;
      break;
  }
  return f * 3U + a;
}

VkFilter to_vk_filter(hal::SamplerFilter filter) noexcept {
  return (filter == hal::SamplerFilter::nearest) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
}

VkSamplerAddressMode to_vk_address_mode(hal::SamplerAddress address) noexcept {
  switch (address) {
    case hal::SamplerAddress::clamp_to_edge:
      return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case hal::SamplerAddress::repeat:
      return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case hal::SamplerAddress::mirrored_repeat:
      return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
  }
  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
}

bool ensure_slot_ubo(VulkanGpuContext::Impl& ctx, CommandSlot& slot,
                     VkDeviceSize required_bytes) noexcept {
  if (required_bytes == 0) {
    return true;
  }
  if (slot.ubo_buffer != VK_NULL_HANDLE && slot.ubo_mapped != nullptr &&
      slot.ubo_capacity >= required_bytes) {
    return true;
  }
  if (slot.ubo_mapped != nullptr && slot.ubo_memory != VK_NULL_HANDLE) {
    vkUnmapMemory(ctx.device, slot.ubo_memory);
    slot.ubo_mapped = nullptr;
  }
  if (slot.ubo_buffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(ctx.device, slot.ubo_buffer, nullptr);
    slot.ubo_buffer = VK_NULL_HANDLE;
  }
  if (slot.ubo_memory != VK_NULL_HANDLE) {
    vkFreeMemory(ctx.device, slot.ubo_memory, nullptr);
    slot.ubo_memory = VK_NULL_HANDLE;
  }
  slot.ubo_capacity = 0;

  const VkDeviceSize alloc_size = std::max<VkDeviceSize>(required_bytes, 4096U);
  if (!ctx.create_buffer(alloc_size, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         slot.ubo_buffer, slot.ubo_memory)) {
    return false;
  }
  if (vkMapMemory(ctx.device, slot.ubo_memory, 0, alloc_size, 0, &slot.ubo_mapped) != VK_SUCCESS ||
      slot.ubo_mapped == nullptr) {
    vkDestroyBuffer(ctx.device, slot.ubo_buffer, nullptr);
    vkFreeMemory(ctx.device, slot.ubo_memory, nullptr);
    slot.ubo_buffer = VK_NULL_HANDLE;
    slot.ubo_memory = VK_NULL_HANDLE;
    slot.ubo_mapped = nullptr;
    return false;
  }
  slot.ubo_capacity = alloc_size;
  return true;
}

struct ProgramCacheKey {
  std::string cache_key;
  hal::PixelFormat output_format = hal::PixelFormat::rgba16f;

  friend bool operator==(const ProgramCacheKey&, const ProgramCacheKey&) noexcept = default;
};

struct ProgramCacheKeyHash {
  std::size_t operator()(const ProgramCacheKey& key) const noexcept {
    const std::size_t h1 = std::hash<std::string>{}(key.cache_key);
    const std::size_t h2 =
        std::hash<std::size_t>{}(static_cast<std::size_t>(key.output_format));
    return h1 ^ (h2 + 0x9e3779b9U + (h1 << 6U) + (h1 >> 2U));
  }
};

// 单个自定义着色器程序持有的全部 Vulkan 管线对象；经 shared_ptr 供在途命令保活，
// 避免异步提交尚未完成时 unload_program 过早销毁 VkPipeline。
struct ProgramResources {
  std::shared_ptr<VkDeviceHolder> device_holder;
  VkDevice device = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
  VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
  hal::PixelFormat output_format = hal::PixelFormat::rgba16f;
  std::uint32_t ubo_binding = 0;
  std::uint32_t ubo_size_bytes = 0;
  bool has_ubo = false;
  std::vector<std::uint32_t> texture_bindings;
  std::string cache_key;

  ~ProgramResources() {
    if (device == VK_NULL_HANDLE) {
      return;
    }
    if (pipeline != VK_NULL_HANDLE) {
      vkDestroyPipeline(device, pipeline, nullptr);
      pipeline = VK_NULL_HANDLE;
    }
    if (pipe_layout != VK_NULL_HANDLE) {
      vkDestroyPipelineLayout(device, pipe_layout, nullptr);
      pipe_layout = VK_NULL_HANDLE;
    }
    if (set_layout != VK_NULL_HANDLE) {
      vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
      set_layout = VK_NULL_HANDLE;
    }
  }
};

}  // namespace

class VulkanRenderer::Impl::CustomShaderRenderer final : public hal::ICustomShaderRenderer {
 public:
  CustomShaderRenderer(VulkanGpuContext& ctx, VulkanRenderer::Impl& renderer_impl)
      : ctx_(ctx), renderer_impl_(renderer_impl) {}

  ~CustomShaderRenderer() override { destroy_all(); }

  bool init() noexcept {
    if (!ctx_.valid() || renderer_impl_.ctx_impl == nullptr ||
        renderer_impl_.ctx_impl->device == VK_NULL_HANDLE) {
      return false;
    }
    VkDevice dev = renderer_impl_.ctx_impl->device;

    vert_shader_module_ = vk_create_shader_module(
        dev, kSpvCustomFullscreenVert,
        sizeof(kSpvCustomFullscreenVert) / sizeof(std::uint32_t));
    if (vert_shader_module_ == VK_NULL_HANDLE) {
      destroy_all();
      return false;
    }

    constexpr std::array<hal::SamplerFilter, 2> kFilters{
        hal::SamplerFilter::linear, hal::SamplerFilter::nearest};
    constexpr std::array<hal::SamplerAddress, 3> kAddresses{
        hal::SamplerAddress::clamp_to_edge,
        hal::SamplerAddress::repeat,
        hal::SamplerAddress::mirrored_repeat,
    };
    for (hal::SamplerFilter f : kFilters) {
      for (hal::SamplerAddress a : kAddresses) {
        VkSamplerCreateInfo s_info{};
        s_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        s_info.magFilter = to_vk_filter(f);
        s_info.minFilter = to_vk_filter(f);
        s_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        s_info.addressModeU = to_vk_address_mode(a);
        s_info.addressModeV = to_vk_address_mode(a);
        s_info.addressModeW = to_vk_address_mode(a);
        s_info.minLod = 0.0F;
        s_info.maxLod = 0.0F;
        s_info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        VkSampler sampler = VK_NULL_HANDLE;
        if (vkCreateSampler(dev, &s_info, nullptr, &sampler) != VK_SUCCESS ||
            sampler == VK_NULL_HANDLE) {
          destroy_all();
          return false;
        }
        samplers_[sampler_index(f, a)] = sampler;
      }
    }

    core::BufferTraits static_traits;
    static_traits.create = []() -> void* {
      return hal::to_texture_payload(new VulkanTextureStorage{});
    };
    static_traits.destroy = [](void* payload) {
      delete hal::texture_storage_cast<VulkanTextureStorage>(payload);
    };
    static_traits.reset = [](void* payload) {
      auto* s = hal::texture_storage_cast<VulkanTextureStorage>(payload);
      s->destroy_gpu_resources();
      s->owner.reset();
      s->device_holder.reset();
      s->device = VK_NULL_HANDLE;
      s->native_texture = nullptr;
      s->completion_fence = 0;
    };
    static_traits.payload_size = 0;
    // max_retained = 0：只读静态纹理不在池中滞留，最后一个 FrameRef 释放时立即销毁 VkImage/VkDeviceMemory。
    static_texture_pool_ = std::make_unique<core::FrameBufferPool>(std::move(static_traits), 0);
    return true;
  }

  core::Expected<hal::ShaderProgramHandle> load_program(
      const hal::ShaderProgramDesc& desc) override {
    if (!ctx_.valid() || !renderer_impl_.ready || renderer_impl_.ctx_impl == nullptr ||
        vert_shader_module_ == VK_NULL_HANDLE) {
      return core::ErrorCode::not_ready;
    }
    if (!is_supported_output_format(desc.output_format)) {
      return core::ErrorCode::unsupported_format;
    }
    if (desc.vulkan_spv.size() < kSpirvMinBytes ||
        (desc.vulkan_spv.size() % sizeof(std::uint32_t)) != 0U) {
      return core::ErrorCode::invalid_argument;
    }
    std::uint32_t magic = 0;
    std::memcpy(&magic, desc.vulkan_spv.data(), sizeof(magic));
    if (magic != kSpirvMagic) {
      return core::ErrorCode::unsupported_format;
    }
    if (desc.ubo_size_bytes > kMaxCustomUboBytes) {
      return core::ErrorCode::invalid_argument;
    }
    if (desc.texture_bindings.size() > kMaxCustomTextureBindings) {
      return core::ErrorCode::invalid_argument;
    }

    const bool has_ubo = (desc.ubo_size_bytes > 0U);
    for (std::size_t i = 0; i < desc.texture_bindings.size(); ++i) {
      const std::uint32_t b = desc.texture_bindings[i];
      if (has_ubo && b == desc.ubo_binding) {
        return core::ErrorCode::invalid_argument;
      }
      for (std::size_t j = i + 1U; j < desc.texture_bindings.size(); ++j) {
        if (desc.texture_bindings[j] == b) {
          return core::ErrorCode::invalid_argument;
        }
      }
    }

    if (!desc.cache_key.empty()) {
      std::lock_guard<std::mutex> lock(program_mutex_);
      const ProgramCacheKey key{desc.cache_key, desc.output_format};
      const auto it = cache_index_.find(key);
      if (it != cache_index_.end()) {
        return it->second;
      }
    }

    const std::size_t word_count = desc.vulkan_spv.size() / sizeof(std::uint32_t);
    std::vector<std::uint32_t> spv_words(word_count);
    std::memcpy(spv_words.data(), desc.vulkan_spv.data(), desc.vulkan_spv.size());

    VkDevice dev = renderer_impl_.ctx_impl->device;
    VkShaderModule frag_mod = vk_create_shader_module(dev, spv_words.data(), spv_words.size());
    if (frag_mod == VK_NULL_HANDLE) {
      return core::ErrorCode::render_failed;
    }

    std::vector<VkDescriptorSetLayoutBinding> bindings;
    bindings.reserve(desc.texture_bindings.size() + (has_ubo ? 1U : 0U));
    if (has_ubo) {
      VkDescriptorSetLayoutBinding ubo_b{};
      ubo_b.binding = desc.ubo_binding;
      ubo_b.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      ubo_b.descriptorCount = 1;
      ubo_b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
      ubo_b.pImmutableSamplers = nullptr;
      bindings.push_back(ubo_b);
    }
    for (const std::uint32_t tex_binding : desc.texture_bindings) {
      VkDescriptorSetLayoutBinding tex_b{};
      tex_b.binding = tex_binding;
      tex_b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      tex_b.descriptorCount = 1;
      tex_b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
      tex_b.pImmutableSamplers = nullptr;
      bindings.push_back(tex_b);
    }

    auto prog = std::make_shared<ProgramResources>();
    prog->device_holder = renderer_impl_.ctx_impl->device_holder;
    prog->device = dev;
    prog->output_format = desc.output_format;
    prog->ubo_binding = desc.ubo_binding;
    prog->ubo_size_bytes = desc.ubo_size_bytes;
    prog->has_ubo = has_ubo;
    prog->texture_bindings = desc.texture_bindings;
    prog->cache_key = desc.cache_key;

    VkDescriptorSetLayoutCreateInfo dsl_info{};
    dsl_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dsl_info.bindingCount = static_cast<std::uint32_t>(bindings.size());
    dsl_info.pBindings = bindings.empty() ? nullptr : bindings.data();
    if (vkCreateDescriptorSetLayout(dev, &dsl_info, nullptr, &prog->set_layout) != VK_SUCCESS ||
        prog->set_layout == VK_NULL_HANDLE) {
      vkDestroyShaderModule(dev, frag_mod, nullptr);
      return core::ErrorCode::render_failed;
    }

    VkPipelineLayoutCreateInfo pl_info{};
    pl_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl_info.setLayoutCount = 1;
    pl_info.pSetLayouts = &prog->set_layout;
    pl_info.pushConstantRangeCount = 0;
    pl_info.pPushConstantRanges = nullptr;
    if (vkCreatePipelineLayout(dev, &pl_info, nullptr, &prog->pipe_layout) != VK_SUCCESS ||
        prog->pipe_layout == VK_NULL_HANDLE) {
      vkDestroyShaderModule(dev, frag_mod, nullptr);
      return core::ErrorCode::render_failed;
    }

    // 使用 CLEAR 语义的 rp_compose（清空为 (0,0,0,0)），与 Metal 后端对齐，避免片段着色器 discard 时泄露池残留像素。
    VkRenderPass target_rp = renderer_impl_.rp_compose[format_index(desc.output_format)];
    prog->pipeline = create_graphics_pipeline(dev, target_rp, prog->pipe_layout,
                                              vert_shader_module_, frag_mod,
                                              VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false,
                                              hal::BlendMode::source_over);
    vkDestroyShaderModule(dev, frag_mod, nullptr);
    if (prog->pipeline == VK_NULL_HANDLE) {
      return core::ErrorCode::render_failed;
    }

    std::shared_ptr<ProgramResources> duplicate_discard;
    hal::ShaderProgramHandle assigned = hal::kInvalidShaderProgram;
    {
      std::lock_guard<std::mutex> lock(program_mutex_);
      if (!desc.cache_key.empty()) {
        const ProgramCacheKey key{desc.cache_key, desc.output_format};
        const auto it = cache_index_.find(key);
        if (it != cache_index_.end()) {
          duplicate_discard = std::move(prog);
          assigned = it->second;
        } else {
          assigned = next_handle_++;
          programs_.emplace(assigned, std::move(prog));
          cache_index_.emplace(key, assigned);
        }
      } else {
        assigned = next_handle_++;
        programs_.emplace(assigned, std::move(prog));
      }
    }
    duplicate_discard.reset();
    return assigned;
  }

  void unload_program(hal::ShaderProgramHandle handle) noexcept override {
    if (handle == hal::kInvalidShaderProgram) {
      return;
    }
    std::shared_ptr<ProgramResources> removed;
    {
      std::lock_guard<std::mutex> lock(program_mutex_);
      const auto it = programs_.find(handle);
      if (it == programs_.end()) {
        return;
      }
      removed = std::move(it->second);
      programs_.erase(it);
      if (removed && !removed->cache_key.empty()) {
        const ProgramCacheKey key{removed->cache_key, removed->output_format};
        const auto cache_it = cache_index_.find(key);
        if (cache_it != cache_index_.end() && cache_it->second == handle) {
          cache_index_.erase(cache_it);
        }
      }
    }
    // 锁外释放：若无在途渲染持有该 shared_ptr 则立即销毁 Vulkan 管线，否则由 fence 回调安全延迟销毁。
    removed.reset();
  }

  core::Expected<core::FrameRef> upload_static_texture(
      const hal::StaticTextureDesc& desc) override {
    if (!ctx_.valid() || !renderer_impl_.ready || renderer_impl_.ctx_impl == nullptr ||
        static_texture_pool_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (desc.width == 0 || desc.height == 0 || desc.width > kMaxTextureSize ||
        desc.height > kMaxTextureSize) {
      return core::ErrorCode::invalid_argument;
    }
    const std::size_t expected_bytes =
        static_cast<std::size_t>(desc.width) * static_cast<std::size_t>(desc.height) * 4U;
    if (desc.rgba8_pixels.size() != expected_bytes) {
      return core::ErrorCode::invalid_argument;
    }

    VulkanGpuContext::Impl* gpu_ctx = renderer_impl_.ctx_impl;
    const bool use_srgb =
        (desc.color_mode == hal::StaticTextureColorMode::working_color &&
         desc.target_working_color.transfer == hal::TransferFunction::linear);
    const VkFormat vk_fmt = use_srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT |
                                    VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

    core::BufferHandle handle = static_texture_pool_->acquire();
    if (!handle.valid()) {
      return core::ErrorCode::render_failed;
    }
    auto* storage = hal::texture_storage_cast<VulkanTextureStorage>(handle.data());
    if (storage == nullptr) {
      return core::ErrorCode::render_failed;
    }

    storage->device_holder = gpu_ctx->device_holder;
    storage->device = gpu_ctx->device;
    storage->width = desc.width;
    storage->height = desc.height;
    storage->format = hal::PixelFormat::rgba8;
    storage->kind = hal::TextureKind::native_texture;
    storage->completion_fence = 0;
    if (desc.color_mode == hal::StaticTextureColorMode::working_color) {
      storage->color = desc.target_working_color;
      storage->color.alpha = hal::AlphaMode::straight;
    } else {
      storage->color = hal::ColorInfo{};
    }
    storage->native_texture = storage;

    if (!gpu_ctx->create_image_plane(vk_fmt, desc.width, desc.height, usage, storage->planes[0])) {
      return core::ErrorCode::render_failed;
    }
    storage->plane_count = 1;

    core::FrameRef frame(std::move(handle));
    std::uint64_t upload_seq = 0;
    {
      std::lock_guard<std::mutex> qlock(gpu_ctx->queue_mutex);
      if (!gpu_ctx->upload_planes_locked(*storage, frame, desc.rgba8_pixels.data(),
                                         hal::PixelFormat::rgba8, desc.width, desc.height,
                                         &upload_seq)) {
        return core::ErrorCode::render_failed;
      }
    }

    storage->completion_fence = upload_seq;
    frame.set_sync(core::FrameSync{upload_seq});
    return frame;
  }

  core::Expected<core::FrameRef> builtin_texture(hal::BuiltinTextureKind kind) override {
    std::size_t idx = 0;
    std::array<std::uint8_t, 4> pixel{};
    switch (kind) {
      case hal::BuiltinTextureKind::black:
        idx = 0;
        pixel = {0U, 0U, 0U, 255U};
        break;
      case hal::BuiltinTextureKind::white:
        idx = 1;
        pixel = {255U, 255U, 255U, 255U};
        break;
      case hal::BuiltinTextureKind::transparent:
        idx = 2;
        pixel = {0U, 0U, 0U, 0U};
        break;
      default:
        return core::ErrorCode::invalid_argument;
    }

    {
      std::lock_guard<std::mutex> lock(builtin_mutex_);
      if (builtin_textures_[idx].valid()) {
        return builtin_textures_[idx];
      }
    }

    hal::StaticTextureDesc desc{};
    desc.rgba8_pixels = std::span<const std::uint8_t>(pixel.data(), pixel.size());
    desc.width = 1;
    desc.height = 1;
    desc.color_mode = hal::StaticTextureColorMode::data;
    auto uploaded = upload_static_texture(desc);
    if (!uploaded) {
      return uploaded.error();
    }

    std::lock_guard<std::mutex> lock(builtin_mutex_);
    if (!builtin_textures_[idx].valid()) {
      builtin_textures_[idx] = uploaded.value();
    }
    return builtin_textures_[idx];
  }

  core::Task<core::Expected<hal::RenderResult>> render(const hal::CustomShaderRequest& request,
                                                       const core::VideoToken& token) override {
    co_await core::schedule_on(ctx_.executor());

    if (!ctx_.valid() || !renderer_impl_.ready || renderer_impl_.ctx_impl == nullptr) {
      co_return core::ErrorCode::not_ready;
    }
    if (token.cancelled()) {
      co_return core::ErrorCode::cancelled;
    }
    if (request.program == hal::kInvalidShaderProgram) {
      co_return core::ErrorCode::invalid_argument;
    }

    const hal::TextureDescriptor out_desc = request.output;
    if (out_desc.width == 0 || out_desc.height == 0 || out_desc.width > kMaxTextureSize ||
        out_desc.height > kMaxTextureSize) {
      co_return core::ErrorCode::invalid_argument;
    }
    if (!is_supported_output_format(out_desc.format)) {
      co_return core::ErrorCode::unsupported_format;
    }
    if (out_desc.kind != hal::TextureKind::native_texture &&
        out_desc.kind != hal::TextureKind::cpu_buffer) {
      co_return core::ErrorCode::unsupported_format;
    }
    if (out_desc.kind == hal::TextureKind::cpu_buffer &&
        out_desc.format == hal::PixelFormat::rgba16f) {
      co_return core::ErrorCode::unsupported_format;
    }
    if (request.output_color.hdr()) {
      co_return core::ErrorCode::unsupported_format;
    }

    std::shared_ptr<ProgramResources> prog;
    {
      std::lock_guard<std::mutex> lock(program_mutex_);
      const auto it = programs_.find(request.program);
      if (it != programs_.end()) {
        prog = it->second;
      }
    }
    if (!prog || prog->pipeline == VK_NULL_HANDLE) {
      co_return core::ErrorCode::invalid_argument;
    }
    if (prog->output_format != out_desc.format) {
      co_return core::ErrorCode::unsupported_format;
    }
    if (prog->has_ubo && request.uniform_bytes.size() < prog->ubo_size_bytes) {
      co_return core::ErrorCode::invalid_argument;
    }

    // 校验纹理绑定与管线 DescriptorSetLayout 严格匹配，提前拦截无效或缺失的纹理槽位。
    std::vector<const hal::ShaderTextureBinding*> validated_bindings;
    validated_bindings.reserve(prog->texture_bindings.size());
    std::vector<bool> seen_binding(prog->texture_bindings.size(), false);
    for (const hal::ShaderTextureBinding& tb : request.textures) {
      const auto it =
          std::find(prog->texture_bindings.begin(), prog->texture_bindings.end(), tb.binding);
      if (it == prog->texture_bindings.end()) {
        co_return core::ErrorCode::invalid_argument;
      }
      const std::size_t slot_idx =
          static_cast<std::size_t>(std::distance(prog->texture_bindings.begin(), it));
      if (seen_binding[slot_idx]) {
        co_return core::ErrorCode::invalid_argument;
      }
      if (!tb.texture.valid()) {
        co_return core::ErrorCode::invalid_argument;
      }
      const auto* src_storage =
          hal::texture_storage_cast<VulkanTextureStorage>(tb.texture.payload());
      if (src_storage == nullptr || src_storage->plane_count == 0 ||
          src_storage->planes[0].view == VK_NULL_HANDLE) {
        co_return core::ErrorCode::unsupported_format;
      }
      seen_binding[slot_idx] = true;
      validated_bindings.push_back(&tb);
    }
    if (validated_bindings.size() != prog->texture_bindings.size()) {
      co_return core::ErrorCode::invalid_argument;
    }

    const auto started = std::chrono::steady_clock::now();
    core::BufferHandle out_handle = ctx_.texture_pool(out_desc).acquire();
    if (!out_handle.valid()) {
      co_return core::ErrorCode::render_failed;
    }
    auto* out_storage = hal::texture_storage_cast<VulkanTextureStorage>(out_handle.data());
    out_storage->color = request.output_color;
    out_storage->color.alpha = hal::AlphaMode::premultiplied;
    if (out_desc.format == hal::PixelFormat::rgba16f) {
      out_storage->color.bit_depth = hal::BitDepth::float16;
      if (out_storage->color.transfer == hal::TransferFunction::unspecified) {
        out_storage->color.transfer = hal::TransferFunction::linear;
      }
    }
    out_storage->completion_fence = 0;

    const std::size_t fmt_idx = format_index(out_desc.format);
    VkRenderPass target_rp = renderer_impl_.rp_compose[fmt_idx];
    VkFramebuffer fb = ensure_framebuffer(*out_storage, target_rp);
    if (fb == VK_NULL_HANDLE) {
      co_return core::ErrorCode::render_failed;
    }

    CommandSlot* slot = renderer_impl_.acquire_slot();
    if (slot == nullptr) {
      co_return core::ErrorCode::render_failed;
    }

    VulkanGpuContext::Impl* gpu_ctx = renderer_impl_.ctx_impl;
    VkDevice dev = gpu_ctx->device;
    vkResetCommandBuffer(slot->cmd, 0);
    vkResetDescriptorPool(dev, slot->desc_pool, 0);

    VkDeviceSize ubo_range = 0;
    if (prog->has_ubo) {
      ubo_range = static_cast<VkDeviceSize>(prog->ubo_size_bytes);
      if (!ensure_slot_ubo(*gpu_ctx, *slot, ubo_range)) {
        renderer_impl_.release_slot(slot);
        co_return core::ErrorCode::render_failed;
      }
      std::memcpy(slot->ubo_mapped, request.uniform_bytes.data(), prog->ubo_size_bytes);
    }

    VkDescriptorSetAllocateInfo ds_alloc{};
    ds_alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ds_alloc.descriptorPool = slot->desc_pool;
    ds_alloc.descriptorSetCount = 1;
    ds_alloc.pSetLayouts = &prog->set_layout;
    VkDescriptorSet desc_set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(dev, &ds_alloc, &desc_set) != VK_SUCCESS ||
        desc_set == VK_NULL_HANDLE) {
      renderer_impl_.release_slot(slot);
      co_return core::ErrorCode::render_failed;
    }

    VkDescriptorBufferInfo ubo_info{};
    std::vector<VkDescriptorImageInfo> img_infos(validated_bindings.size());
    std::vector<VkWriteDescriptorSet> writes;
    writes.reserve(validated_bindings.size() + (prog->has_ubo ? 1U : 0U));

    if (prog->has_ubo) {
      ubo_info.buffer = slot->ubo_buffer;
      ubo_info.offset = 0;
      ubo_info.range = ubo_range;

      VkWriteDescriptorSet ubo_write{};
      ubo_write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      ubo_write.dstSet = desc_set;
      ubo_write.dstBinding = prog->ubo_binding;
      ubo_write.descriptorCount = 1;
      ubo_write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      ubo_write.pBufferInfo = &ubo_info;
      writes.push_back(ubo_write);
    }

    for (std::size_t i = 0; i < validated_bindings.size(); ++i) {
      const hal::ShaderTextureBinding& tb = *validated_bindings[i];
      const auto* src_storage =
          hal::texture_storage_cast<VulkanTextureStorage>(tb.texture.payload());
      img_infos[i].sampler = samplers_[sampler_index(tb.filter, tb.address)];
      img_infos[i].imageView = src_storage->planes[0].view;
      img_infos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

      VkWriteDescriptorSet tex_write{};
      tex_write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      tex_write.dstSet = desc_set;
      tex_write.dstBinding = tb.binding;
      tex_write.descriptorCount = 1;
      tex_write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      tex_write.pImageInfo = &img_infos[i];
      writes.push_back(tex_write);
    }

    if (!writes.empty()) {
      vkUpdateDescriptorSets(dev, static_cast<std::uint32_t>(writes.size()), writes.data(), 0,
                             nullptr);
    }

    VkCommandBufferBeginInfo begin_info{};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(slot->cmd, &begin_info) != VK_SUCCESS) {
      renderer_impl_.release_slot(slot);
      co_return core::ErrorCode::render_failed;
    }

    // 防御性输入布局检查：确保非 SHADER_READ_ONLY_OPTIMAL（如 cpu_buffer 输出留下的
    // TRANSFER_SRC_OPTIMAL）在采样前插入显式图像布局屏障。
    for (const hal::ShaderTextureBinding* tb : validated_bindings) {
      auto* src_storage =
          hal::texture_storage_cast<VulkanTextureStorage>(tb->texture.mutable_payload());
      VulkanPlane& plane = src_storage->planes[0];
      if (plane.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        VkPipelineStageFlags src_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        VkAccessFlags src_access = 0;
        if (plane.layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
          src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
          src_access = VK_ACCESS_TRANSFER_READ_BIT;
        } else if (plane.layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
          src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
          src_access = VK_ACCESS_TRANSFER_WRITE_BIT;
        } else if (plane.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
          src_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
          src_access = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        }
        vk_cmd_transition_image(slot->cmd, plane.image, plane.layout,
                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, src_stage,
                                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, src_access,
                                VK_ACCESS_SHADER_READ_BIT);
        plane.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      }
    }

    VkClearValue clear_val{};
    clear_val.color = VkClearColorValue{{0.0F, 0.0F, 0.0F, 0.0F}};

    VkRenderPassBeginInfo rp_begin{};
    rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp_begin.renderPass = target_rp;
    rp_begin.framebuffer = fb;
    rp_begin.renderArea.offset = {0, 0};
    rp_begin.renderArea.extent = {out_desc.width, out_desc.height};
    rp_begin.clearValueCount = 1;
    rp_begin.pClearValues = &clear_val;

    vkCmdBeginRenderPass(slot->cmd, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport vp{};
    vp.x = 0.0F;
    vp.y = 0.0F;
    vp.width = static_cast<float>(out_desc.width);
    vp.height = static_cast<float>(out_desc.height);
    vp.minDepth = 0.0F;
    vp.maxDepth = 1.0F;
    vkCmdSetViewport(slot->cmd, 0, 1, &vp);

    VkRect2D scissor{};
    scissor.offset = {0, 0};
    scissor.extent = {out_desc.width, out_desc.height};
    vkCmdSetScissor(slot->cmd, 0, 1, &scissor);

    vkCmdBindPipeline(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, prog->pipeline);
    vkCmdBindDescriptorSets(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, prog->pipe_layout, 0, 1,
                            &desc_set, 0, nullptr);
    vkCmdDraw(slot->cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(slot->cmd);

    if (out_desc.kind == hal::TextureKind::cpu_buffer) {
      if (out_storage->readback_buffer == VK_NULL_HANDLE ||
          out_storage->readback_mapped == nullptr) {
        renderer_impl_.release_slot(slot);
        co_return core::ErrorCode::render_failed;
      }
      vk_cmd_transition_image(slot->cmd, out_storage->planes[0].image,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);

      VkBufferImageCopy region{};
      region.bufferOffset = 0;
      region.bufferRowLength = 0;
      region.bufferImageHeight = 0;
      region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      region.imageSubresource.mipLevel = 0;
      region.imageSubresource.baseArrayLayer = 0;
      region.imageSubresource.layerCount = 1;
      region.imageExtent = {out_desc.width, out_desc.height, 1};
      vkCmdCopyImageToBuffer(slot->cmd, out_storage->planes[0].image,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out_storage->readback_buffer, 1,
                             &region);

      vk_cmd_transition_image(slot->cmd, out_storage->planes[0].image,
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                              VK_ACCESS_SHADER_READ_BIT);

      VkMemoryBarrier mem_barrier{};
      mem_barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
      mem_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      mem_barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      vkCmdPipelineBarrier(slot->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                           1, &mem_barrier, 0, nullptr, 0, nullptr);
      out_storage->planes[0].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    } else {
      out_storage->planes[0].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
      renderer_impl_.release_slot(slot);
      co_return core::ErrorCode::render_failed;
    }

    core::FrameRef out_frame(std::move(out_handle));
    auto held_frames = std::make_shared<std::vector<core::FrameRef>>();
    held_frames->reserve(validated_bindings.size() + 1U);
    std::uint64_t wait_seq = 0;
    for (const hal::ShaderTextureBinding* tb : validated_bindings) {
      wait_seq = std::max(wait_seq, tb->texture.sync().seq);
      held_frames->push_back(tb->texture);
    }
    held_frames->push_back(out_frame);

    const bool async =
        gpu_ctx->timeline_available() && out_desc.kind != hal::TextureKind::cpu_buffer;
    std::shared_ptr<core::CallbackAwaiter> done;
    if (!async) {
      done = std::make_shared<core::CallbackAwaiter>(&ctx_.executor());
    }

    std::uint64_t seq = 0;
    {
      std::lock_guard<std::mutex> qlock(gpu_ctx->queue_mutex);
      wait_seq = std::max(wait_seq, gpu_ctx->last_timeline_seq_locked());
      seq = gpu_ctx->next_timeline_seq_locked();
      vkResetFences(dev, 1, &slot->fence);
      if (!gpu_ctx->submit_locked(slot->cmd, slot->fence, wait_seq, seq)) {
        renderer_impl_.release_slot(slot);
        co_return core::ErrorCode::render_failed;
      }
    }

    VulkanRenderer::Impl* impl_ptr = &renderer_impl_;
    gpu_ctx->enqueue_fence(
        slot->fence, done,
        [impl_ptr, slot, held_frames = std::move(held_frames), prog = std::move(prog)]() mutable {
          held_frames.reset();
          prog.reset();
          impl_ptr->release_slot(slot);
        });

    if (async) {
      out_frame.set_sync(core::FrameSync{seq});
      out_storage->completion_fence = seq;
    } else {
      co_await *done;
    }

    if (token.cancelled()) {
      co_return core::ErrorCode::cancelled;
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - started);
    co_return hal::RenderResult{std::move(out_frame), async ? seq : 0, elapsed};
  }

 private:
  void destroy_all() noexcept {
    {
      std::lock_guard<std::mutex> lock(program_mutex_);
      cache_index_.clear();
      programs_.clear();
    }
    {
      std::lock_guard<std::mutex> lock(builtin_mutex_);
      for (core::FrameRef& ref : builtin_textures_) {
        ref.reset();
      }
    }
    static_texture_pool_.reset();

    if (renderer_impl_.ctx_impl != nullptr && renderer_impl_.ctx_impl->device != VK_NULL_HANDLE) {
      VkDevice dev = renderer_impl_.ctx_impl->device;
      for (VkSampler& sampler : samplers_) {
        if (sampler != VK_NULL_HANDLE) {
          vkDestroySampler(dev, sampler, nullptr);
          sampler = VK_NULL_HANDLE;
        }
      }
      if (vert_shader_module_ != VK_NULL_HANDLE) {
        vkDestroyShaderModule(dev, vert_shader_module_, nullptr);
        vert_shader_module_ = VK_NULL_HANDLE;
      }
    }
  }

  VulkanGpuContext& ctx_;
  VulkanRenderer::Impl& renderer_impl_;

  VkShaderModule vert_shader_module_ = VK_NULL_HANDLE;
  std::array<VkSampler, kSamplerCount> samplers_{
      VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE,
      VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};

  std::unique_ptr<core::FrameBufferPool> static_texture_pool_;

  std::mutex builtin_mutex_;
  std::array<core::FrameRef, kBuiltinTextureCount> builtin_textures_{};

  std::mutex program_mutex_;
  hal::ShaderProgramHandle next_handle_ = 1;
  std::unordered_map<hal::ShaderProgramHandle, std::shared_ptr<ProgramResources>> programs_;
  std::unordered_map<ProgramCacheKey, hal::ShaderProgramHandle, ProgramCacheKeyHash> cache_index_;
};

std::unique_ptr<hal::ICustomShaderRenderer>
VulkanRenderer::Impl::create_custom_shader_renderer(VulkanGpuContext& ctx, Impl& impl) {
  auto renderer = std::make_unique<CustomShaderRenderer>(ctx, impl);
  if (!renderer->init()) {
    return nullptr;
  }
  return renderer;
}

}  // namespace yacut::platform::vulkan
