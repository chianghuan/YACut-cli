// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// VulkanRenderer 的公共入口与基础设施：实例生命周期、能力查询、
// 离屏管线 / RenderPass 工厂，以及三条实现单元共用的命令槽池。
//
// 具体 GPU 工作分在另三个翻译单元：
//   vulkan_color_convert_renderer.cpp —— convert（单轨色彩归一化）
//   vulkan_compositor_renderer.cpp    —— render（多轨图层合成）
//   vulkan_custom_shader_renderer.cpp —— custom_shader（.yafx 自定义着色器全屏绘制）

#include "yacut/platform/vulkan/vulkan_renderer_internal.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "yacut/platform/vulkan/vulkan_internal.hpp"

// 由 glslangValidator 在构建期生成的内嵌 SPIR-V 着色器字节码。
#include "color_convert_nv12_frag_spv.hpp"
#include "color_convert_rgb_frag_spv.hpp"
#include "color_convert_vert_spv.hpp"
#include "color_convert_yuv420p_frag_spv.hpp"
#include "color_convert_yuva_frag_spv.hpp"
#include "compose_frag_spv.hpp"
#include "compose_vert_spv.hpp"

namespace yacut::platform::vulkan {
namespace {

VkDescriptorSetLayout create_sampler_set_layout(VkDevice device, std::uint32_t count) noexcept {
  std::vector<VkDescriptorSetLayoutBinding> bindings(count);
  for (std::uint32_t i = 0; i < count; ++i) {
    bindings[i].binding = i;
    bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[i].descriptorCount = 1;
    bindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[i].pImmutableSamplers = nullptr;
  }
  VkDescriptorSetLayoutCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  info.bindingCount = count;
  info.pBindings = bindings.data();
  VkDescriptorSetLayout layout = VK_NULL_HANDLE;
  if (vkCreateDescriptorSetLayout(device, &info, nullptr, &layout) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  return layout;
}

VkDescriptorSetLayout create_color_convert_set_layout(VkDevice device,
                                                        std::uint32_t plane_count) noexcept {
  std::vector<VkDescriptorSetLayoutBinding> bindings;
  bindings.reserve(static_cast<std::size_t>(plane_count) + 1U);
  for (std::uint32_t i = 0; i < plane_count; ++i) {
    VkDescriptorSetLayoutBinding b{};
    b.binding = i;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings.push_back(b);
  }
  // binding 4 固定承载可选 3D Color LUT（sampler3D），无 LUT 时绑定 1x1x1 dummy 纹理。
  VkDescriptorSetLayoutBinding lut_b{};
  lut_b.binding = 4U;
  lut_b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  lut_b.descriptorCount = 1;
  lut_b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
  bindings.push_back(lut_b);

  VkDescriptorSetLayoutCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  info.bindingCount = static_cast<std::uint32_t>(bindings.size());
  info.pBindings = bindings.data();
  VkDescriptorSetLayout layout = VK_NULL_HANDLE;
  if (vkCreateDescriptorSetLayout(device, &info, nullptr, &layout) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  return layout;
}

std::uint16_t float32_to_float16(float value) noexcept {
  std::uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  const std::uint32_t sign = (bits >> 16U) & 0x8000U;
  const std::int32_t exp = static_cast<std::int32_t>((bits >> 23U) & 0xFFU) - 127 + 15;
  const std::uint32_t mant = bits & 0x007FFFFFU;
  if (exp <= 0) {
    if (exp < -10) {
      return static_cast<std::uint16_t>(sign);
    }
    const std::uint32_t m = (mant | 0x00800000U) >> static_cast<std::uint32_t>(1 - exp);
    return static_cast<std::uint16_t>(sign | ((m + 0x00001000U) >> 13U));
  }
  if (exp >= 31) {
    return static_cast<std::uint16_t>(sign | 0x7BFFU);
  }
  return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10U) |
                                    ((mant + 0x00001000U) >> 13U));
}

void destroy_lut3d_entry(VkDevice dev, Lut3DEntry& entry) noexcept {
  if (entry.view != VK_NULL_HANDLE) {
    vkDestroyImageView(dev, entry.view, nullptr);
    entry.view = VK_NULL_HANDLE;
  }
  if (entry.image != VK_NULL_HANDLE) {
    vkDestroyImage(dev, entry.image, nullptr);
    entry.image = VK_NULL_HANDLE;
  }
  if (entry.memory != VK_NULL_HANDLE) {
    vkFreeMemory(dev, entry.memory, nullptr);
    entry.memory = VK_NULL_HANDLE;
  }
  entry.hash = 0;
  entry.edge_size = 0;
}

bool upload_lut3d_entry(VulkanGpuContext::Impl& ctx, std::uint32_t edge,
                        const float* rgba_floats, std::uint64_t hash, Lut3DEntry& out) noexcept {
  if (ctx.device == VK_NULL_HANDLE || ctx.physical_device == VK_NULL_HANDLE || edge < 1U ||
      rgba_floats == nullptr) {
    return false;
  }
  VkFormatProperties fp{};
  vkGetPhysicalDeviceFormatProperties(ctx.physical_device, VK_FORMAT_R32G32B32A32_SFLOAT, &fp);
  const bool use_f32 =
      (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0U;
  const VkFormat fmt = use_f32 ? VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_R16G16B16A16_SFLOAT;
  const std::size_t texel_count = static_cast<std::size_t>(edge) * edge * edge;
  const VkDeviceSize upload_bytes =
      static_cast<VkDeviceSize>(texel_count) * (use_f32 ? 16U : 8U);

  VkBuffer staging = VK_NULL_HANDLE;
  VkDeviceMemory staging_mem = VK_NULL_HANDLE;
  if (!ctx.create_buffer(upload_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         staging, staging_mem)) {
    return false;
  }
  void* mapped = nullptr;
  if (vkMapMemory(ctx.device, staging_mem, 0, upload_bytes, 0, &mapped) != VK_SUCCESS ||
      mapped == nullptr) {
    vkDestroyBuffer(ctx.device, staging, nullptr);
    vkFreeMemory(ctx.device, staging_mem, nullptr);
    return false;
  }
  if (use_f32) {
    std::memcpy(mapped, rgba_floats, static_cast<std::size_t>(upload_bytes));
  } else {
    auto* dst16 = static_cast<std::uint16_t*>(mapped);
    const std::size_t n_floats = texel_count * 4U;
    for (std::size_t i = 0; i < n_floats; ++i) {
      dst16[i] = float32_to_float16(rgba_floats[i]);
    }
  }
  vkUnmapMemory(ctx.device, staging_mem);

  Lut3DEntry entry{};
  entry.hash = hash;
  entry.edge_size = edge;

  VkImageCreateInfo img_info{};
  img_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  img_info.imageType = VK_IMAGE_TYPE_3D;
  img_info.format = fmt;
  img_info.extent = {edge, edge, edge};
  img_info.mipLevels = 1;
  img_info.arrayLayers = 1;
  img_info.samples = VK_SAMPLE_COUNT_1_BIT;
  img_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  img_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  img_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  img_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

  bool ok = (vkCreateImage(ctx.device, &img_info, nullptr, &entry.image) == VK_SUCCESS);
  if (ok) {
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(ctx.device, entry.image, &req);
    const std::uint32_t mem_type =
        ctx.find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mem_type;
    ok = (mem_type != UINT32_MAX &&
          vkAllocateMemory(ctx.device, &ai, nullptr, &entry.memory) == VK_SUCCESS &&
          vkBindImageMemory(ctx.device, entry.image, entry.memory, 0) == VK_SUCCESS);
  }
  if (ok) {
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = entry.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_3D;
    vi.format = fmt;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    ok = (vkCreateImageView(ctx.device, &vi, nullptr, &entry.view) == VK_SUCCESS);
  }

  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  if (ok) {
    VkCommandPoolCreateInfo cp{};
    cp.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cp.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    cp.queueFamilyIndex = ctx.graphics_queue_family;
    VkFenceCreateInfo fi{};
    fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    ok = (vkCreateCommandPool(ctx.device, &cp, nullptr, &pool) == VK_SUCCESS &&
          vkCreateFence(ctx.device, &fi, nullptr, &fence) == VK_SUCCESS);
    if (ok) {
      VkCommandBufferAllocateInfo cba{};
      cba.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
      cba.commandPool = pool;
      cba.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      cba.commandBufferCount = 1;
      ok = (vkAllocateCommandBuffers(ctx.device, &cba, &cmd) == VK_SUCCESS);
    }
  }
  if (ok) {
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    ok = (vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS);
    if (ok) {
      vk_cmd_transition_image(cmd, entry.image, VK_IMAGE_LAYOUT_UNDEFINED,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                              VK_ACCESS_TRANSFER_WRITE_BIT);
      VkBufferImageCopy copy{};
      copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      copy.imageSubresource.layerCount = 1;
      copy.imageExtent = {edge, edge, edge};
      vkCmdCopyBufferToImage(cmd, staging, entry.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                             &copy);
      vk_cmd_transition_image(cmd, entry.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                              VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
      ok = (vkEndCommandBuffer(cmd) == VK_SUCCESS);
    }
    if (ok) {
      VkSubmitInfo si{};
      si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
      si.commandBufferCount = 1;
      si.pCommandBuffers = &cmd;
      std::lock_guard<std::mutex> qlock(ctx.queue_mutex);
      ok = (vkQueueSubmit(ctx.graphics_queue, 1, &si, fence) == VK_SUCCESS);
    }
    if (ok) {
      ok = (vkWaitForFences(ctx.device, 1, &fence, VK_TRUE, 2'000'000'000ULL) == VK_SUCCESS);
    }
  }

  if (fence != VK_NULL_HANDLE) vkDestroyFence(ctx.device, fence, nullptr);
  if (pool != VK_NULL_HANDLE) vkDestroyCommandPool(ctx.device, pool, nullptr);
  vkDestroyBuffer(ctx.device, staging, nullptr);
  vkFreeMemory(ctx.device, staging_mem, nullptr);

  if (!ok) {
    destroy_lut3d_entry(ctx.device, entry);
    return false;
  }
  out = entry;
  return true;
}

VkPipelineLayout create_pipeline_layout(VkDevice device, VkDescriptorSetLayout set_layout,
                                        VkShaderStageFlags pc_stages,
                                        std::uint32_t pc_size) noexcept {
  VkPushConstantRange pc_range{};
  pc_range.stageFlags = pc_stages;
  pc_range.offset = 0;
  pc_range.size = pc_size;

  VkPipelineLayoutCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  info.setLayoutCount = 1;
  info.pSetLayouts = &set_layout;
  info.pushConstantRangeCount = 1;
  info.pPushConstantRanges = &pc_range;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  if (vkCreatePipelineLayout(device, &info, nullptr, &layout) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  return layout;
}

VkRenderPass create_offscreen_render_pass(VkDevice device, VkFormat format,
                                          VkAttachmentLoadOp load_op) noexcept {
  VkAttachmentDescription att{};
  att.format = format;
  att.samples = VK_SAMPLE_COUNT_1_BIT;
  att.loadOp = load_op;
  att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  att.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

  VkAttachmentReference ref{};
  ref.attachment = 0;
  ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

  VkSubpassDescription subpass{};
  subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  subpass.colorAttachmentCount = 1;
  subpass.pColorAttachments = &ref;

  std::array<VkSubpassDependency, 2> deps{};
  deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
  deps[0].dstSubpass = 0;
  deps[0].srcStageMask =
      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  deps[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

  deps[1].srcSubpass = 0;
  deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
  deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
  deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;

  VkRenderPassCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
  info.attachmentCount = 1;
  info.pAttachments = &att;
  info.subpassCount = 1;
  info.pSubpasses = &subpass;
  info.dependencyCount = static_cast<std::uint32_t>(deps.size());
  info.pDependencies = deps.data();

  VkRenderPass rp = VK_NULL_HANDLE;
  if (vkCreateRenderPass(device, &info, nullptr, &rp) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  return rp;
}

}  // namespace

VkPipeline create_graphics_pipeline(VkDevice device, VkRenderPass render_pass,
                                    VkPipelineLayout layout, VkShaderModule vs, VkShaderModule fs,
                                    VkPrimitiveTopology topology, bool enable_blend,
                                    hal::BlendMode blend_mode) noexcept {
  if (device == VK_NULL_HANDLE || render_pass == VK_NULL_HANDLE || layout == VK_NULL_HANDLE ||
      vs == VK_NULL_HANDLE || fs == VK_NULL_HANDLE) {
    return VK_NULL_HANDLE;
  }

  std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
  stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  stages[0].module = vs;
  stages[0].pName = "main";
  stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  stages[1].module = fs;
  stages[1].pName = "main";

  VkPipelineVertexInputStateCreateInfo vertex_input{};
  vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

  VkPipelineInputAssemblyStateCreateInfo input_assembly{};
  input_assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  input_assembly.topology = topology;

  VkPipelineViewportStateCreateInfo viewport_state{};
  viewport_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
  viewport_state.viewportCount = 1;
  viewport_state.scissorCount = 1;

  VkPipelineRasterizationStateCreateInfo raster{};
  raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  raster.polygonMode = VK_POLYGON_MODE_FILL;
  raster.cullMode = VK_CULL_MODE_NONE;
  raster.frontFace = VK_FRONT_FACE_CLOCKWISE;
  raster.lineWidth = 1.0F;

  VkPipelineMultisampleStateCreateInfo msaa{};
  msaa.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  msaa.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

  VkPipelineColorBlendAttachmentState blend_att{};
  blend_att.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                             VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
  if (enable_blend) {
    blend_att.blendEnable = VK_TRUE;
    blend_att.colorBlendOp = VK_BLEND_OP_ADD;
    blend_att.alphaBlendOp = VK_BLEND_OP_ADD;
    if (blend_mode == hal::BlendMode::source_over) {
      // 统一 Premultiplied Alpha Porter-Duff source-over，支持透明画布与嵌套合成。
      blend_att.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
      blend_att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
      blend_att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
      blend_att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    } else if (blend_mode == hal::BlendMode::add) {
      blend_att.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
      blend_att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
      blend_att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
      blend_att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    } else {
      // multiply：片元已输出 premult 混合因子 c.rgb + (1 - c.a)，用 dst * src_out 精确混合。
      blend_att.srcColorBlendFactor = VK_BLEND_FACTOR_DST_COLOR;
      blend_att.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
      blend_att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
      blend_att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    }
  } else {
    blend_att.blendEnable = VK_FALSE;
  }

  VkPipelineColorBlendStateCreateInfo blend{};
  blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  blend.attachmentCount = 1;
  blend.pAttachments = &blend_att;

  const std::array<VkDynamicState, 2> dyn_states{VK_DYNAMIC_STATE_VIEWPORT,
                                                 VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo dynamic{};
  dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
  dynamic.dynamicStateCount = static_cast<std::uint32_t>(dyn_states.size());
  dynamic.pDynamicStates = dyn_states.data();

  VkGraphicsPipelineCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  info.stageCount = static_cast<std::uint32_t>(stages.size());
  info.pStages = stages.data();
  info.pVertexInputState = &vertex_input;
  info.pInputAssemblyState = &input_assembly;
  info.pViewportState = &viewport_state;
  info.pRasterizationState = &raster;
  info.pMultisampleState = &msaa;
  info.pColorBlendState = &blend;
  info.pDynamicState = &dynamic;
  info.layout = layout;
  info.renderPass = render_pass;
  info.subpass = 0;

  VkPipeline pipeline = VK_NULL_HANDLE;
  if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) !=
      VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  return pipeline;
}

CommandSlot::~CommandSlot() {
  if (device == VK_NULL_HANDLE) {
    return;
  }
  if (ubo_mapped != nullptr && ubo_memory != VK_NULL_HANDLE) {
    vkUnmapMemory(device, ubo_memory);
    ubo_mapped = nullptr;
  }
  if (ubo_buffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(device, ubo_buffer, nullptr);
    ubo_buffer = VK_NULL_HANDLE;
  }
  if (ubo_memory != VK_NULL_HANDLE) {
    vkFreeMemory(device, ubo_memory, nullptr);
    ubo_memory = VK_NULL_HANDLE;
  }
  ubo_capacity = 0;
  if (fence != VK_NULL_HANDLE) {
    vkDestroyFence(device, fence, nullptr);
  }
  if (desc_pool != VK_NULL_HANDLE) {
    vkDestroyDescriptorPool(device, desc_pool, nullptr);
  }
  if (cmd_pool != VK_NULL_HANDLE) {
    vkDestroyCommandPool(device, cmd_pool, nullptr);
  }
}

VkFramebuffer ensure_framebuffer(VulkanTextureStorage& storage, VkRenderPass rp) noexcept {
  if (storage.cached_framebuffer != VK_NULL_HANDLE) {
    return storage.cached_framebuffer;
  }
  if (storage.device == VK_NULL_HANDLE || storage.plane_count == 0 ||
      storage.planes[0].view == VK_NULL_HANDLE) {
    return VK_NULL_HANDLE;
  }
  VkFramebufferCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
  info.renderPass = rp;
  info.attachmentCount = 1;
  info.pAttachments = &storage.planes[0].view;
  info.width = storage.planes[0].width;
  info.height = storage.planes[0].height;
  info.layers = 1;
  if (vkCreateFramebuffer(storage.device, &info, nullptr, &storage.cached_framebuffer) !=
      VK_SUCCESS) {
    storage.cached_framebuffer = VK_NULL_HANDLE;
    return VK_NULL_HANDLE;
  }
  storage.cached_render_pass = rp;
  return storage.cached_framebuffer;
}

VulkanRenderer::Impl::Impl(VulkanGpuContext& ctx) : ctx_impl(ctx.impl()) {
  if (!ctx.valid() || ctx_impl == nullptr) {
    return;
  }
  VkDevice dev = ctx_impl->device;

  VkSamplerCreateInfo s_info{};
  s_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
  s_info.magFilter = VK_FILTER_LINEAR;
  s_info.minFilter = VK_FILTER_LINEAR;
  s_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
  s_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  s_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  s_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  if (vkCreateSampler(dev, &s_info, nullptr, &linear_sampler) != VK_SUCCESS) {
    return;
  }

  set_layout_1 = create_sampler_set_layout(dev, 1);
  set_layout_cc_1 = create_color_convert_set_layout(dev, 1);
  set_layout_cc_2 = create_color_convert_set_layout(dev, 2);
  set_layout_cc_3 = create_color_convert_set_layout(dev, 3);
  set_layout_cc_4 = create_color_convert_set_layout(dev, 4);
  if (set_layout_1 == VK_NULL_HANDLE || set_layout_cc_1 == VK_NULL_HANDLE ||
      set_layout_cc_2 == VK_NULL_HANDLE || set_layout_cc_3 == VK_NULL_HANDLE ||
      set_layout_cc_4 == VK_NULL_HANDLE) {
    return;
  }

  const std::array<float, 4> identity_texel{0.0F, 0.0F, 0.0F, 1.0F};
  if (!upload_lut3d_entry(*ctx_impl, 1U, identity_texel.data(), 0ULL, dummy_lut)) {
    return;
  }

  layout_nv12 = create_pipeline_layout(dev, set_layout_cc_2, VK_SHADER_STAGE_FRAGMENT_BIT,
                                       sizeof(ColorConvertPushConstants));
  layout_yuv420p = create_pipeline_layout(dev, set_layout_cc_3, VK_SHADER_STAGE_FRAGMENT_BIT,
                                          sizeof(ColorConvertPushConstants));
  layout_yuva = create_pipeline_layout(dev, set_layout_cc_4, VK_SHADER_STAGE_FRAGMENT_BIT,
                                       sizeof(ColorConvertPushConstants));
  layout_rgb = create_pipeline_layout(dev, set_layout_cc_1, VK_SHADER_STAGE_FRAGMENT_BIT,
                                      sizeof(ColorConvertPushConstants));
  layout_compose =
      create_pipeline_layout(dev, set_layout_1,
                             VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                             sizeof(ComposePushConstants));
  if (layout_nv12 == VK_NULL_HANDLE || layout_yuv420p == VK_NULL_HANDLE ||
      layout_yuva == VK_NULL_HANDLE || layout_rgb == VK_NULL_HANDLE ||
      layout_compose == VK_NULL_HANDLE) {
    return;
  }

  VkShaderModule mod_cc_vs = vk_create_shader_module(
      dev, kSpvColorConvertVert, sizeof(kSpvColorConvertVert) / sizeof(std::uint32_t));
  VkShaderModule mod_cc_nv12 = vk_create_shader_module(
      dev, kSpvColorConvertNv12Frag, sizeof(kSpvColorConvertNv12Frag) / sizeof(std::uint32_t));
  VkShaderModule mod_cc_yuv = vk_create_shader_module(
      dev, kSpvColorConvertYuvFrag, sizeof(kSpvColorConvertYuvFrag) / sizeof(std::uint32_t));
  VkShaderModule mod_cc_yuva = vk_create_shader_module(
      dev, kSpvColorConvertYuvaFrag, sizeof(kSpvColorConvertYuvaFrag) / sizeof(std::uint32_t));
  VkShaderModule mod_cc_rgb = vk_create_shader_module(
      dev, kSpvColorConvertRgbFrag, sizeof(kSpvColorConvertRgbFrag) / sizeof(std::uint32_t));
  VkShaderModule mod_comp_vs =
      vk_create_shader_module(dev, kSpvComposeVert, sizeof(kSpvComposeVert) / sizeof(std::uint32_t));
  VkShaderModule mod_comp_fs =
      vk_create_shader_module(dev, kSpvComposeFrag, sizeof(kSpvComposeFrag) / sizeof(std::uint32_t));

  const std::array<VkFormat, kFormatCount> fmts{
      VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT};
  bool ok = (mod_cc_vs != VK_NULL_HANDLE && mod_cc_nv12 != VK_NULL_HANDLE &&
             mod_cc_yuv != VK_NULL_HANDLE && mod_cc_yuva != VK_NULL_HANDLE &&
             mod_cc_rgb != VK_NULL_HANDLE && mod_comp_vs != VK_NULL_HANDLE &&
             mod_comp_fs != VK_NULL_HANDLE);

  for (std::size_t f = 0; ok && f < kFormatCount; ++f) {
    rp_convert[f] = create_offscreen_render_pass(dev, fmts[f], VK_ATTACHMENT_LOAD_OP_DONT_CARE);
    rp_compose[f] = create_offscreen_render_pass(dev, fmts[f], VK_ATTACHMENT_LOAD_OP_CLEAR);
    if (rp_convert[f] == VK_NULL_HANDLE || rp_compose[f] == VK_NULL_HANDLE) {
      ok = false;
      break;
    }
    pso_nv12[f] = create_graphics_pipeline(dev, rp_convert[f], layout_nv12, mod_cc_vs, mod_cc_nv12,
                                           VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false,
                                           hal::BlendMode::source_over);
    pso_yuv420p[f] = create_graphics_pipeline(dev, rp_convert[f], layout_yuv420p, mod_cc_vs,
                                              mod_cc_yuv, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
                                              false, hal::BlendMode::source_over);
    pso_yuva[f] = create_graphics_pipeline(dev, rp_convert[f], layout_yuva, mod_cc_vs,
                                           mod_cc_yuva, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
                                           false, hal::BlendMode::source_over);
    pso_rgb[f] = create_graphics_pipeline(dev, rp_convert[f], layout_rgb, mod_cc_vs, mod_cc_rgb,
                                          VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false,
                                          hal::BlendMode::source_over);
    pso_compose[f][0] = create_graphics_pipeline(
        dev, rp_compose[f], layout_compose, mod_comp_vs, mod_comp_fs,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, true, hal::BlendMode::source_over);
    pso_compose[f][1] =
        create_graphics_pipeline(dev, rp_compose[f], layout_compose, mod_comp_vs, mod_comp_fs,
                                 VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, true, hal::BlendMode::add);
    pso_compose[f][2] = create_graphics_pipeline(
        dev, rp_compose[f], layout_compose, mod_comp_vs, mod_comp_fs,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, true, hal::BlendMode::multiply);

    ok = (pso_nv12[f] != VK_NULL_HANDLE && pso_yuv420p[f] != VK_NULL_HANDLE &&
          pso_yuva[f] != VK_NULL_HANDLE && pso_rgb[f] != VK_NULL_HANDLE &&
          pso_compose[f][0] != VK_NULL_HANDLE && pso_compose[f][1] != VK_NULL_HANDLE &&
          pso_compose[f][2] != VK_NULL_HANDLE);
  }

  if (mod_cc_vs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_cc_vs, nullptr);
  if (mod_cc_nv12 != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_cc_nv12, nullptr);
  if (mod_cc_yuv != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_cc_yuv, nullptr);
  if (mod_cc_yuva != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_cc_yuva, nullptr);
  if (mod_cc_rgb != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_cc_rgb, nullptr);
  if (mod_comp_vs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_comp_vs, nullptr);
  if (mod_comp_fs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_comp_fs, nullptr);

  ready = ok;
  if (ready) {
    custom_shader = create_custom_shader_renderer(ctx, *this);
  }
}

VulkanRenderer::Impl::~Impl() {
  if (ctx_impl == nullptr || ctx_impl->device == VK_NULL_HANDLE) {
    custom_shader.reset();
    return;
  }
  ctx_impl->drain_fences();
  VkDevice dev = ctx_impl->device;
  {
    std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
    vkDeviceWaitIdle(dev);
  }
  // 严格在 vkDeviceWaitIdle 之后、rp_convert 与 VkDevice 销毁之前释放所有自定义着色器管线与纹理。
  custom_shader.reset();
  {
    std::lock_guard<std::mutex> slock(slot_mutex);
    free_slots.clear();
    all_slots.clear();
  }
  for (std::size_t f = 0; f < kFormatCount; ++f) {
    if (pso_nv12[f] != VK_NULL_HANDLE) vkDestroyPipeline(dev, pso_nv12[f], nullptr);
    if (pso_yuv420p[f] != VK_NULL_HANDLE) vkDestroyPipeline(dev, pso_yuv420p[f], nullptr);
    if (pso_yuva[f] != VK_NULL_HANDLE) vkDestroyPipeline(dev, pso_yuva[f], nullptr);
    if (pso_rgb[f] != VK_NULL_HANDLE) vkDestroyPipeline(dev, pso_rgb[f], nullptr);
    for (std::size_t b = 0; b < 3; ++b) {
      if (pso_compose[f][b] != VK_NULL_HANDLE) {
        vkDestroyPipeline(dev, pso_compose[f][b], nullptr);
      }
    }
    if (rp_convert[f] != VK_NULL_HANDLE) vkDestroyRenderPass(dev, rp_convert[f], nullptr);
    if (rp_compose[f] != VK_NULL_HANDLE) vkDestroyRenderPass(dev, rp_compose[f], nullptr);
  }
  if (layout_nv12 != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, layout_nv12, nullptr);
  if (layout_yuv420p != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, layout_yuv420p, nullptr);
  if (layout_yuva != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, layout_yuva, nullptr);
  if (layout_rgb != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, layout_rgb, nullptr);
  if (layout_compose != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, layout_compose, nullptr);
  if (set_layout_1 != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, set_layout_1, nullptr);
  if (set_layout_cc_1 != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, set_layout_cc_1, nullptr);
  if (set_layout_cc_2 != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, set_layout_cc_2, nullptr);
  if (set_layout_cc_3 != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, set_layout_cc_3, nullptr);
  if (set_layout_cc_4 != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, set_layout_cc_4, nullptr);
  for (Lut3DEntry& entry : lut3d_cache) {
    destroy_lut3d_entry(dev, entry);
  }
  lut3d_cache.clear();
  destroy_lut3d_entry(dev, dummy_lut);
  if (linear_sampler != VK_NULL_HANDLE) vkDestroySampler(dev, linear_sampler, nullptr);
}

VkImageView VulkanRenderer::Impl::ensure_color_lut_view(
    const core::BakedColorLut3D* lut) noexcept {
  if (lut == nullptr || !lut->valid() || ctx_impl == nullptr) {
    return dummy_lut.view;
  }
  std::lock_guard<std::mutex> lock(lut_mutex);
  for (const Lut3DEntry& entry : lut3d_cache) {
    if (entry.hash == lut->hash && entry.edge_size == lut->edge_size &&
        entry.view != VK_NULL_HANDLE) {
      return entry.view;
    }
  }
  Lut3DEntry uploaded{};
  if (!upload_lut3d_entry(*ctx_impl, lut->edge_size, lut->rgba.data(), lut->hash, uploaded)) {
    return dummy_lut.view;
  }
  constexpr std::size_t kMaxCachedLuts = 8U;
  if (lut3d_cache.size() >= kMaxCachedLuts) {
    {
      std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
      vkDeviceWaitIdle(ctx_impl->device);
    }
    destroy_lut3d_entry(ctx_impl->device, lut3d_cache.front());
    lut3d_cache.erase(lut3d_cache.begin());
  }
  lut3d_cache.push_back(uploaded);
  return uploaded.view;
}

CommandSlot* VulkanRenderer::Impl::acquire_slot() {
  std::lock_guard<std::mutex> lock(slot_mutex);
  if (!free_slots.empty()) {
    CommandSlot* slot = free_slots.back();
    free_slots.pop_back();
    return slot;
  }

  auto slot = std::make_unique<CommandSlot>();
  slot->device = ctx_impl->device;

  VkCommandPoolCreateInfo cp_info{};
  cp_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  cp_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  cp_info.queueFamilyIndex = ctx_impl->graphics_queue_family;
  if (vkCreateCommandPool(ctx_impl->device, &cp_info, nullptr, &slot->cmd_pool) != VK_SUCCESS) {
    return nullptr;
  }

  VkCommandBufferAllocateInfo cb_info{};
  cb_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  cb_info.commandPool = slot->cmd_pool;
  cb_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cb_info.commandBufferCount = 1;
  if (vkAllocateCommandBuffers(ctx_impl->device, &cb_info, &slot->cmd) != VK_SUCCESS) {
    return nullptr;
  }

  std::array<VkDescriptorPoolSize, 2> pool_sizes{};
  pool_sizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  pool_sizes[0].descriptorCount = kMaxLayerCount * 5U;
  pool_sizes[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  pool_sizes[1].descriptorCount = 16U;

  VkDescriptorPoolCreateInfo dp_info{};
  dp_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  dp_info.maxSets = kMaxLayerCount + 4U;
  dp_info.poolSizeCount = static_cast<std::uint32_t>(pool_sizes.size());
  dp_info.pPoolSizes = pool_sizes.data();
  if (vkCreateDescriptorPool(ctx_impl->device, &dp_info, nullptr, &slot->desc_pool) !=
      VK_SUCCESS) {
    return nullptr;
  }

  VkFenceCreateInfo f_info{};
  f_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  if (vkCreateFence(ctx_impl->device, &f_info, nullptr, &slot->fence) != VK_SUCCESS) {
    return nullptr;
  }

  CommandSlot* raw = slot.get();
  all_slots.push_back(std::move(slot));
  return raw;
}

void VulkanRenderer::Impl::release_slot(CommandSlot* slot) noexcept {
  if (slot == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(slot_mutex);
  free_slots.push_back(slot);
}

VulkanRenderer::VulkanRenderer(VulkanContextOptions options)
    : context_(std::move(options)), impl_(std::make_unique<Impl>(context_)) {}

VulkanRenderer::~VulkanRenderer() { reset_pools(); }

bool VulkanRenderer::valid() const noexcept {
  return context_.valid() && impl_ != nullptr && impl_->ready;
}

hal::RendererCapabilities VulkanRenderer::query_capabilities() const noexcept {
  return hal::RendererCapabilities{
      kMaxTextureSize,
      kMaxTextureSize,
      kMaxLayerCount,
      std::span<const hal::PixelFormat>(kOutputFormats.data(), kOutputFormats.size()),
      std::span<const hal::TransferFunction>(kTransferFunctions.data(), kTransferFunctions.size()),
  };
}

std::chrono::nanoseconds VulkanRenderer::latency() const noexcept {
  return std::chrono::nanoseconds{impl_->latency_ns.load(std::memory_order_relaxed)};
}

hal::IGpuContext& VulkanRenderer::context() noexcept { return context_; }

hal::ICustomShaderRenderer* VulkanRenderer::custom_shader_renderer() noexcept {
  return (impl_ != nullptr) ? impl_->custom_shader.get() : nullptr;
}

void VulkanRenderer::reset_pools() noexcept { context_.clear_pools(); }

}  // namespace yacut::platform::vulkan
