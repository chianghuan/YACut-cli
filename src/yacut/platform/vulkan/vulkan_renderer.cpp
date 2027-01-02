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

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/executor/executor.hpp"
#include "yacut/platform/vulkan/vulkan_internal.hpp"

// 由 glslangValidator 在构建期生成的内嵌 SPIR-V 着色器字节码。
#include "clahe_apply_frag_spv.hpp"
#include "clahe_cdf_comp_spv.hpp"
#include "clahe_hist_comp_spv.hpp"
#include "color_convert_nv12_frag_spv.hpp"
#include "color_convert_rgb_frag_spv.hpp"
#include "color_convert_vert_spv.hpp"
#include "color_convert_yuv420p_frag_spv.hpp"
#include "color_convert_yuva_frag_spv.hpp"
#include "color_grade_frag_spv.hpp"
#include "compose_blend_frag_spv.hpp"
#include "compose_frag_spv.hpp"
#include "compose_vert_spv.hpp"

namespace yacut::platform::vulkan {

std::unique_ptr<hal::IVectorRenderer> create_vulkan_vector_renderer(VulkanGpuContext& context);
void trim_vulkan_vector_renderer(hal::IVectorRenderer* renderer) noexcept;
void reset_vulkan_vector_renderer(hal::IVectorRenderer* renderer) noexcept;

namespace {

VkDescriptorSetLayout create_sampler_set_layout(VkDevice device, std::uint32_t count) {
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
                                                        std::uint32_t plane_count) {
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
  VkAttachmentDescription att{};  // NOLINT(bugprone-invalid-enum-default-initialization)
  att.format = format;
  att.samples = VK_SAMPLE_COUNT_1_BIT;
  att.loadOp = load_op;
  att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  att.initialLayout = (load_op == VK_ATTACHMENT_LOAD_OP_LOAD)
                          ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                          : VK_IMAGE_LAYOUT_UNDEFINED;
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
  deps[0].dstAccessMask =
      VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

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

  std::array<VkPipelineShaderStageCreateInfo, 2> stages{};  // NOLINT(bugprone-invalid-enum-default-initialization)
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

  VkPipelineMultisampleStateCreateInfo msaa{};  // NOLINT(bugprone-invalid-enum-default-initialization)
  msaa.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  msaa.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

  VkPipelineColorBlendAttachmentState blend_att{};
  blend_att.colorWriteMask =
      static_cast<VkColorComponentFlags>(VK_COLOR_COMPONENT_R_BIT) |
      static_cast<VkColorComponentFlags>(VK_COLOR_COMPONENT_G_BIT) |
      static_cast<VkColorComponentFlags>(VK_COLOR_COMPONENT_B_BIT) |
      static_cast<VkColorComponentFlags>(VK_COLOR_COMPONENT_A_BIT);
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
    } else if (blend_mode == hal::BlendMode::screen) {
      // Premultiplied Alpha screen: C_o = C_s * (1 - C_d) + C_d, A_o = A_s + A_d * (1 - A_s)
      blend_att.srcColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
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
  if (clahe_cdf_plane.view != VK_NULL_HANDLE) {
    vkDestroyImageView(device, clahe_cdf_plane.view, nullptr);
    clahe_cdf_plane.view = VK_NULL_HANDLE;
  }
  if (clahe_cdf_plane.image != VK_NULL_HANDLE) {
    vkDestroyImage(device, clahe_cdf_plane.image, nullptr);
    clahe_cdf_plane.image = VK_NULL_HANDLE;
  }
  if (clahe_cdf_plane.memory != VK_NULL_HANDLE) {
    vkFreeMemory(device, clahe_cdf_plane.memory, nullptr);
    clahe_cdf_plane.memory = VK_NULL_HANDLE;
  }
  if (clahe_hist_buffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(device, clahe_hist_buffer, nullptr);
    clahe_hist_buffer = VK_NULL_HANDLE;
  }
  if (clahe_hist_memory != VK_NULL_HANDLE) {
    vkFreeMemory(device, clahe_hist_memory, nullptr);
    clahe_hist_memory = VK_NULL_HANDLE;
  }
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
  set_layout_2 = create_sampler_set_layout(dev, 2);
  set_layout_cc_1 = create_color_convert_set_layout(dev, 1);
  set_layout_cc_2 = create_color_convert_set_layout(dev, 2);
  set_layout_cc_3 = create_color_convert_set_layout(dev, 3);
  set_layout_cc_4 = create_color_convert_set_layout(dev, 4);
  if (set_layout_1 == VK_NULL_HANDLE || set_layout_2 == VK_NULL_HANDLE ||
      set_layout_cc_1 == VK_NULL_HANDLE || set_layout_cc_2 == VK_NULL_HANDLE ||
      set_layout_cc_3 == VK_NULL_HANDLE || set_layout_cc_4 == VK_NULL_HANDLE) {
    return;
  }

  const std::array<float, 4> identity_texel{0.0F, 0.0F, 0.0F, 1.0F};
  if (!vk_upload_lut3d_entry(*ctx_impl, 1U, identity_texel.data(), 0ULL,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, dummy_lut)) {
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
  layout_compose_blend =
      create_pipeline_layout(dev, set_layout_2, VK_SHADER_STAGE_FRAGMENT_BIT,
                             sizeof(ComposeBlendPushConstants));
  layout_color_grade =
      create_pipeline_layout(dev, set_layout_cc_1, VK_SHADER_STAGE_FRAGMENT_BIT,
                             sizeof(ColorGradePushConstants));
  if (layout_nv12 == VK_NULL_HANDLE || layout_yuv420p == VK_NULL_HANDLE ||
      layout_yuva == VK_NULL_HANDLE || layout_rgb == VK_NULL_HANDLE ||
      layout_compose == VK_NULL_HANDLE || layout_compose_blend == VK_NULL_HANDLE ||
      layout_color_grade == VK_NULL_HANDLE) {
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
  VkShaderModule mod_comp_blend_fs = vk_create_shader_module(
      dev, kSpvComposeBlendFrag, sizeof(kSpvComposeBlendFrag) / sizeof(std::uint32_t));
  VkShaderModule mod_color_grade_fs = vk_create_shader_module(
      dev, kSpvColorGradeFrag, sizeof(kSpvColorGradeFrag) / sizeof(std::uint32_t));

  const std::array<VkFormat, kFormatCount> fmts{
      VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT};
  bool ok = (mod_cc_vs != VK_NULL_HANDLE && mod_cc_nv12 != VK_NULL_HANDLE &&
             mod_cc_yuv != VK_NULL_HANDLE && mod_cc_yuva != VK_NULL_HANDLE &&
             mod_cc_rgb != VK_NULL_HANDLE && mod_comp_vs != VK_NULL_HANDLE &&
             mod_comp_fs != VK_NULL_HANDLE && mod_comp_blend_fs != VK_NULL_HANDLE &&
             mod_color_grade_fs != VK_NULL_HANDLE);

  for (std::size_t f = 0; ok && f < kFormatCount; ++f) {
    rp_convert[f] = create_offscreen_render_pass(dev, fmts[f], VK_ATTACHMENT_LOAD_OP_DONT_CARE);
    rp_compose[f] = create_offscreen_render_pass(dev, fmts[f], VK_ATTACHMENT_LOAD_OP_CLEAR);
    rp_compose_load[f] = create_offscreen_render_pass(dev, fmts[f], VK_ATTACHMENT_LOAD_OP_LOAD);
    if (rp_convert[f] == VK_NULL_HANDLE || rp_compose[f] == VK_NULL_HANDLE ||
        rp_compose_load[f] == VK_NULL_HANDLE) {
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
    pso_compose[f][3] = create_graphics_pipeline(
        dev, rp_compose[f], layout_compose, mod_comp_vs, mod_comp_fs,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, true, hal::BlendMode::screen);
    pso_compose_blend[f] = create_graphics_pipeline(
        dev, rp_convert[f], layout_compose_blend, mod_cc_vs, mod_comp_blend_fs,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false, hal::BlendMode::source_over);
    pso_color_grade[f] = create_graphics_pipeline(
        dev, rp_convert[f], layout_color_grade, mod_cc_vs, mod_color_grade_fs,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false, hal::BlendMode::source_over);

    ok = (pso_nv12[f] != VK_NULL_HANDLE && pso_yuv420p[f] != VK_NULL_HANDLE &&
          pso_yuva[f] != VK_NULL_HANDLE && pso_rgb[f] != VK_NULL_HANDLE &&
          pso_compose[f][0] != VK_NULL_HANDLE && pso_compose[f][1] != VK_NULL_HANDLE &&
          pso_compose[f][2] != VK_NULL_HANDLE && pso_compose[f][3] != VK_NULL_HANDLE &&
          pso_compose_blend[f] != VK_NULL_HANDLE && pso_color_grade[f] != VK_NULL_HANDLE);
  }

  if (mod_cc_vs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_cc_vs, nullptr);
  if (mod_cc_nv12 != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_cc_nv12, nullptr);
  if (mod_cc_yuv != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_cc_yuv, nullptr);
  if (mod_cc_yuva != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_cc_yuva, nullptr);
  if (mod_cc_rgb != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_cc_rgb, nullptr);
  if (mod_comp_vs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_comp_vs, nullptr);
  if (mod_comp_fs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_comp_fs, nullptr);
  if (mod_comp_blend_fs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_comp_blend_fs, nullptr);
  if (mod_color_grade_fs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_color_grade_fs, nullptr);

  // 初始化 CLAHE（2x Compute + 1x Fragment），仅依赖 has_compute；失败不影响主渲染器 ready。
  if (ok && ctx_impl->has_compute) {
    std::array<VkDescriptorSetLayoutBinding, 2> hist_bindings{};
    hist_bindings[0].binding = 0U;
    hist_bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    hist_bindings[0].descriptorCount = 1;
    hist_bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    hist_bindings[1].binding = 1U;
    hist_bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    hist_bindings[1].descriptorCount = 1;
    hist_bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo hist_dsl{};
    hist_dsl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    hist_dsl.bindingCount = static_cast<std::uint32_t>(hist_bindings.size());
    hist_dsl.pBindings = hist_bindings.data();
    vkCreateDescriptorSetLayout(dev, &hist_dsl, nullptr, &set_layout_clahe_hist);

    std::array<VkDescriptorSetLayoutBinding, 2> cdf_bindings{};
    cdf_bindings[0].binding = 0U;
    cdf_bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    cdf_bindings[0].descriptorCount = 1;
    cdf_bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    cdf_bindings[1].binding = 1U;
    cdf_bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    cdf_bindings[1].descriptorCount = 1;
    cdf_bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo cdf_dsl{};
    cdf_dsl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    cdf_dsl.bindingCount = static_cast<std::uint32_t>(cdf_bindings.size());
    cdf_dsl.pBindings = cdf_bindings.data();
    vkCreateDescriptorSetLayout(dev, &cdf_dsl, nullptr, &set_layout_clahe_cdf);

    if (set_layout_clahe_hist != VK_NULL_HANDLE && set_layout_clahe_cdf != VK_NULL_HANDLE) {
      layout_clahe_hist = create_pipeline_layout(dev, set_layout_clahe_hist,
                                                 VK_SHADER_STAGE_COMPUTE_BIT,
                                                 sizeof(ClahePushConstants));
      layout_clahe_cdf = create_pipeline_layout(dev, set_layout_clahe_cdf,
                                                VK_SHADER_STAGE_COMPUTE_BIT,
                                                sizeof(ClahePushConstants));
      layout_clahe_apply = create_pipeline_layout(dev, set_layout_2, VK_SHADER_STAGE_FRAGMENT_BIT,
                                                  sizeof(ClahePushConstants));
    }

    if (layout_clahe_hist != VK_NULL_HANDLE && layout_clahe_cdf != VK_NULL_HANDLE &&
        layout_clahe_apply != VK_NULL_HANDLE) {
      VkShaderModule mod_hist = vk_create_shader_module(
          dev, kSpvClaheHistComp, sizeof(kSpvClaheHistComp) / sizeof(std::uint32_t));
      VkShaderModule mod_cdf = vk_create_shader_module(
          dev, kSpvClaheCdfComp, sizeof(kSpvClaheCdfComp) / sizeof(std::uint32_t));
      VkShaderModule mod_apply_vs = vk_create_shader_module(
          dev, kSpvColorConvertVert, sizeof(kSpvColorConvertVert) / sizeof(std::uint32_t));
      VkShaderModule mod_apply_fs = vk_create_shader_module(
          dev, kSpvClaheApplyFrag, sizeof(kSpvClaheApplyFrag) / sizeof(std::uint32_t));

      if (mod_hist != VK_NULL_HANDLE && mod_cdf != VK_NULL_HANDLE &&
          mod_apply_vs != VK_NULL_HANDLE && mod_apply_fs != VK_NULL_HANDLE) {
        VkComputePipelineCreateInfo hist_ci{};  // NOLINT(bugprone-invalid-enum-default-initialization)
        hist_ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        hist_ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        hist_ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        hist_ci.stage.module = mod_hist;
        hist_ci.stage.pName = "main";
        hist_ci.layout = layout_clahe_hist;
        vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &hist_ci, nullptr, &cps_clahe_hist);

        VkComputePipelineCreateInfo cdf_ci{};  // NOLINT(bugprone-invalid-enum-default-initialization)
        cdf_ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cdf_ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cdf_ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cdf_ci.stage.module = mod_cdf;
        cdf_ci.stage.pName = "main";
        cdf_ci.layout = layout_clahe_cdf;
        vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cdf_ci, nullptr, &cps_clahe_cdf);

        bool apply_ok = (cps_clahe_hist != VK_NULL_HANDLE && cps_clahe_cdf != VK_NULL_HANDLE);
        for (std::size_t f = 0; apply_ok && f < kFormatCount; ++f) {
          pso_clahe_apply[f] = create_graphics_pipeline(
              dev, rp_convert[f], layout_clahe_apply, mod_apply_vs, mod_apply_fs,
              VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false, hal::BlendMode::source_over);
          apply_ok = (pso_clahe_apply[f] != VK_NULL_HANDLE);
        }
        clahe_ready = apply_ok;
      }

      if (mod_hist != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_hist, nullptr);
      if (mod_cdf != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_cdf, nullptr);
      if (mod_apply_vs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_apply_vs, nullptr);
      if (mod_apply_fs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_apply_fs, nullptr);
    }
  }

  ready = ok;
  if (ready) {
    custom_shader = create_custom_shader_renderer(ctx, *this);
    ctx_impl->set_batch_flush_hook([this]() { flush_active_batch(BatchFlushReason::forced); });
    ctx_impl->strand.set_on_drain_idle(
        [this]() { flush_active_batch(BatchFlushReason::idle_drain); });
  }
}

VulkanRenderer::Impl::~Impl() {
  try {
    if (ctx_impl == nullptr || ctx_impl->device == VK_NULL_HANDLE) {
      custom_shader.reset();
      return;
    }
    // 严格拆钩顺序：先摘除空闲回调并同步排空 strand，再摘除跨线程刷新钩子，最后强制刷新残留批次。
    ctx_impl->strand.set_on_drain_idle({});
    if (!ctx_impl->strand.is_current()) {
      auto barrier = [](core::SerialExecutor& ex) -> core::Task<void> {
        co_await core::schedule_on(ex);
      }(ctx_impl->strand);
      core::sync_wait(std::move(barrier));
    }
    ctx_impl->clear_batch_flush_hook();
    flush_active_batch(BatchFlushReason::forced);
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
      for (std::size_t b = 0; b < 4; ++b) {
        if (pso_compose[f][b] != VK_NULL_HANDLE) {
          vkDestroyPipeline(dev, pso_compose[f][b], nullptr);
        }
      }
      if (pso_compose_blend[f] != VK_NULL_HANDLE) vkDestroyPipeline(dev, pso_compose_blend[f], nullptr);
      if (pso_color_grade[f] != VK_NULL_HANDLE) vkDestroyPipeline(dev, pso_color_grade[f], nullptr);
      if (pso_clahe_apply[f] != VK_NULL_HANDLE) vkDestroyPipeline(dev, pso_clahe_apply[f], nullptr);
      if (rp_convert[f] != VK_NULL_HANDLE) vkDestroyRenderPass(dev, rp_convert[f], nullptr);
      if (rp_compose[f] != VK_NULL_HANDLE) vkDestroyRenderPass(dev, rp_compose[f], nullptr);
      if (rp_compose_load[f] != VK_NULL_HANDLE) vkDestroyRenderPass(dev, rp_compose_load[f], nullptr);
    }
    if (cps_clahe_hist != VK_NULL_HANDLE) vkDestroyPipeline(dev, cps_clahe_hist, nullptr);
    if (cps_clahe_cdf != VK_NULL_HANDLE) vkDestroyPipeline(dev, cps_clahe_cdf, nullptr);
    if (layout_nv12 != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, layout_nv12, nullptr);
    if (layout_yuv420p != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, layout_yuv420p, nullptr);
    if (layout_yuva != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, layout_yuva, nullptr);
    if (layout_rgb != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, layout_rgb, nullptr);
    if (layout_compose != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, layout_compose, nullptr);
    if (layout_compose_blend != VK_NULL_HANDLE) {
      vkDestroyPipelineLayout(dev, layout_compose_blend, nullptr);
    }
    if (layout_color_grade != VK_NULL_HANDLE) {
      vkDestroyPipelineLayout(dev, layout_color_grade, nullptr);
    }
    if (layout_clahe_hist != VK_NULL_HANDLE) {
      vkDestroyPipelineLayout(dev, layout_clahe_hist, nullptr);
    }
    if (layout_clahe_cdf != VK_NULL_HANDLE) {
      vkDestroyPipelineLayout(dev, layout_clahe_cdf, nullptr);
    }
    if (layout_clahe_apply != VK_NULL_HANDLE) {
      vkDestroyPipelineLayout(dev, layout_clahe_apply, nullptr);
    }
    if (set_layout_1 != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, set_layout_1, nullptr);
    if (set_layout_2 != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, set_layout_2, nullptr);
    if (set_layout_cc_1 != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, set_layout_cc_1, nullptr);
    if (set_layout_cc_2 != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, set_layout_cc_2, nullptr);
    if (set_layout_cc_3 != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, set_layout_cc_3, nullptr);
    if (set_layout_cc_4 != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, set_layout_cc_4, nullptr);
    if (set_layout_clahe_hist != VK_NULL_HANDLE) {
      vkDestroyDescriptorSetLayout(dev, set_layout_clahe_hist, nullptr);
    }
    if (set_layout_clahe_cdf != VK_NULL_HANDLE) {
      vkDestroyDescriptorSetLayout(dev, set_layout_clahe_cdf, nullptr);
    }
    for (Lut3DEntry& entry : lut3d_cache) {
      vk_destroy_lut3d_entry(dev, entry);
    }
    lut3d_cache.clear();
    vk_destroy_lut3d_entry(dev, dummy_lut);
    if (linear_sampler != VK_NULL_HANDLE) vkDestroySampler(dev, linear_sampler, nullptr);
  } catch (...) {
    custom_shader.reset();
    return;
  }
}

VkImageView VulkanRenderer::Impl::ensure_color_lut_view(
    const core::BakedColorLut3D* lut) noexcept {
  if (lut == nullptr || !lut->valid() || ctx_impl == nullptr) {
    return dummy_lut.view;
  }
  Lut3DEntry uploaded{};
  try {
    std::lock_guard<std::mutex> lock(lut_mutex);
    for (const Lut3DEntry& entry : lut3d_cache) {
      if (entry.hash == lut->hash && entry.edge_size == lut->edge_size &&
          entry.view != VK_NULL_HANDLE) {
        return entry.view;
      }
    }
    if (!vk_upload_lut3d_entry(*ctx_impl, lut->edge_size, lut->rgba.data(), lut->hash,
                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, uploaded)) {
      return dummy_lut.view;
    }
    constexpr std::size_t kMaxCachedLuts = 8U;
    if (lut3d_cache.size() >= kMaxCachedLuts) {
      flush_active_batch(BatchFlushReason::forced);
      {
        std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
        vkDeviceWaitIdle(ctx_impl->device);
      }
      vk_destroy_lut3d_entry(ctx_impl->device, lut3d_cache.front());
      lut3d_cache.erase(lut3d_cache.begin());
    }
    lut3d_cache.push_back(uploaded);
    return uploaded.view;
  } catch (...) {
    if (ctx_impl->device != VK_NULL_HANDLE) {
      vk_destroy_lut3d_entry(ctx_impl->device, uploaded);
    }
    return dummy_lut.view;
  }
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

  std::array<VkDescriptorPoolSize, 4> pool_sizes{};
  pool_sizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  pool_sizes[0].descriptorCount = kMaxLayerCount * 5U;
  pool_sizes[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  pool_sizes[1].descriptorCount = 32U;
  pool_sizes[2].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  pool_sizes[2].descriptorCount = 16U;
  pool_sizes[3].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  pool_sizes[3].descriptorCount = 16U;

  VkDescriptorPoolCreateInfo dp_info{};
  dp_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  dp_info.maxSets = kMaxLayerCount + 32U;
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
  try {
    if (slot == nullptr) {
      return;
    }
    std::lock_guard<std::mutex> lock(slot_mutex);
    free_slots.push_back(slot);
  } catch (...) {
    return;
  }
}

void VulkanRenderer::Impl::abort_empty_batch_locked() noexcept {
  if (!active_batch.active()) {
    return;
  }
  CommandSlot* slot = active_batch.slot;
  const std::uint64_t reserved = active_batch.reserved_seq;
  active_batch = {};
  if (slot != nullptr) {
    vkEndCommandBuffer(slot->cmd);
    if (ctx_impl != nullptr && reserved > 0) {
      std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
      if (ctx_impl->timeline_value == reserved) {
        --ctx_impl->timeline_value;
      }
    }
    release_slot(slot);
  }
}

bool VulkanRenderer::Impl::begin_or_continue_batch_locked(std::uint64_t op_wait_seq,
                                                          bool require_fresh_clahe,
                                                          CommandSlot*& out_slot) noexcept {
  try {
    out_slot = nullptr;
    if (ctx_impl == nullptr || ctx_impl->device == VK_NULL_HANDLE) {
      return false;
    }
    if (active_batch.active()) {
      const bool clahe_conflict = require_fresh_clahe && active_batch.used_clahe;
      const bool seq_conflict = (op_wait_seq > active_batch.reserved_seq);
      if (clahe_conflict || seq_conflict) {
        if (!flush_active_batch_locked(BatchFlushReason::forced, nullptr)) {
          return false;
        }
      }
    }

    if (!active_batch.active()) {
      CommandSlot* slot = acquire_slot();
      if (slot == nullptr) {
        return false;
      }
      VkDevice dev = ctx_impl->device;
      vkResetCommandBuffer(slot->cmd, 0);
      vkResetDescriptorPool(dev, slot->desc_pool, 0);
      slot->ubo_cursor = 0;

      VkCommandBufferBeginInfo begin_info{};
      begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
      begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      if (vkBeginCommandBuffer(slot->cmd, &begin_info) != VK_SUCCESS) {
        release_slot(slot);
        return false;
      }

      std::uint64_t wait_seq = 0;
      std::uint64_t reserved_seq = 0;
      {
        std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
        wait_seq = std::max(op_wait_seq, ctx_impl->last_timeline_seq_locked());
        reserved_seq = ctx_impl->next_timeline_seq_locked();
      }

      active_batch.slot = slot;
      active_batch.wait_seq = wait_seq;
      active_batch.reserved_seq = reserved_seq;
      active_batch.op_count = 0;
      active_batch.used_clahe = false;
      active_batch.held_frames.clear();
      active_batch.held_objects.clear();
    }

    out_slot = active_batch.slot;
    return true;
  } catch (...) {
    return false;
  }
}

bool VulkanRenderer::Impl::allocate_desc_sets_or_flush_locked(
    std::uint64_t op_wait_seq, bool require_fresh_clahe, std::uint32_t count,
    const VkDescriptorSetLayout* layouts, VkDescriptorSet* out_sets,
    CommandSlot*& inout_slot) noexcept {
  if (inout_slot == nullptr || ctx_impl == nullptr || count == 0) {
    return false;
  }
  VkDevice dev = ctx_impl->device;
  VkDescriptorSetAllocateInfo ds_alloc{};
  ds_alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  ds_alloc.descriptorPool = inout_slot->desc_pool;
  ds_alloc.descriptorSetCount = count;
  ds_alloc.pSetLayouts = layouts;
  VkResult res = vkAllocateDescriptorSets(dev, &ds_alloc, out_sets);
  if (res == VK_SUCCESS) {
    return true;
  }
  if ((res == VK_ERROR_OUT_OF_POOL_MEMORY || res == VK_ERROR_FRAGMENTED_POOL) &&
      active_batch.op_count > 0) {
    if (!flush_active_batch_locked(BatchFlushReason::forced, nullptr)) {
      return false;
    }
    if (!begin_or_continue_batch_locked(op_wait_seq, require_fresh_clahe, inout_slot)) {
      return false;
    }
    ds_alloc.descriptorPool = inout_slot->desc_pool;
    return vkAllocateDescriptorSets(dev, &ds_alloc, out_sets) == VK_SUCCESS;
  }
  return false;
}

bool VulkanRenderer::Impl::finish_batched_op_locked(
    bool force_sync_flush, std::shared_ptr<core::CallbackAwaiter>& out_done,
    std::uint64_t& out_seq) noexcept {
  try {
    if (!active_batch.active()) {
      return false;
    }
    ++active_batch.op_count;
    ++stats.batched_ops_count;
    out_seq = active_batch.reserved_seq;
    if (force_sync_flush) {
      out_done = std::make_shared<core::CallbackAwaiter>(&ctx_impl->strand);
      return flush_active_batch_locked(BatchFlushReason::forced, out_done);
    }
    if (active_batch.op_count >= kMaxBatchOps) {
      return flush_active_batch_locked(BatchFlushReason::forced, nullptr);
    }
    return true;
  } catch (...) {
    return false;
  }
}

bool VulkanRenderer::Impl::flush_active_batch_locked(
    BatchFlushReason reason, std::shared_ptr<core::CallbackAwaiter> done) noexcept {
  try {
    if (!active_batch.active()) {
      if (done) {
        done->complete();
      }
      return true;
    }
    if (active_batch.op_count == 0) {
      abort_empty_batch_locked();
      if (done) {
        done->complete();
      }
      return true;
    }

    ActiveBatch batch = std::move(active_batch);
    active_batch = {};

    VkDevice dev = ctx_impl->device;
    if (vkEndCommandBuffer(batch.slot->cmd) != VK_SUCCESS) {
      if (batch.reserved_seq > 0) {
        std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
        if (ctx_impl->timeline_value == batch.reserved_seq) {
          --ctx_impl->timeline_value;
        }
      }
      release_slot(batch.slot);
      return false;
    }

    bool submitted = false;
    {
      std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
      vkResetFences(dev, 1, &batch.slot->fence);
      submitted = ctx_impl->submit_locked(batch.slot->cmd, batch.slot->fence, batch.wait_seq,
                                          batch.reserved_seq);
    }
    if (!submitted) {
      release_slot(batch.slot);
      return false;
    }

    ++stats.submit_count;
    if (reason == BatchFlushReason::idle_drain) {
      ++stats.idle_flush_count;
    } else {
      ++stats.forced_flush_count;
    }

    auto held_frames = std::make_shared<std::vector<core::FrameRef>>(std::move(batch.held_frames));
    auto held_objects =
        std::make_shared<std::vector<std::shared_ptr<void>>>(std::move(batch.held_objects));
    CommandSlot* slot = batch.slot;
    Impl* renderer_impl = this;
    ctx_impl->enqueue_fence(
        slot->fence, std::move(done),
        [renderer_impl, slot, held_frames = std::move(held_frames),
         held_objects = std::move(held_objects)]() mutable {
          held_frames.reset();
          held_objects.reset();
          renderer_impl->release_slot(slot);
        });
    return true;
  } catch (...) {
    return false;
  }
}

void VulkanRenderer::Impl::flush_active_batch(BatchFlushReason reason) noexcept {
  try {
    std::lock_guard<std::mutex> lock(batch_mutex);
    static_cast<void>(flush_active_batch_locked(reason, nullptr));
  } catch (...) {
    return;
  }
}

VulkanRenderer::VulkanRenderer(VulkanContextOptions options)
    : context_(std::move(options)),
      impl_(std::make_unique<Impl>(context_)),
      vector_renderer_(create_vulkan_vector_renderer(context_)) {}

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

hal::IClaheRenderer* VulkanRenderer::clahe_renderer() noexcept {
  return (valid() && impl_ != nullptr && impl_->clahe_ready) ? this : nullptr;
}

void VulkanRenderer::reset_pools() noexcept {
  if (impl_ != nullptr) {
    impl_->flush_active_batch(Impl::BatchFlushReason::forced);
  }
  reset_vulkan_vector_renderer(vector_renderer_.get());
  context_.clear_pools();
}

void VulkanRenderer::trim_caches() noexcept {
  if (impl_ != nullptr) {
    impl_->flush_active_batch(Impl::BatchFlushReason::forced);
  }
  trim_vulkan_vector_renderer(vector_renderer_.get());
  try {
    if (impl_ != nullptr && impl_->ctx_impl != nullptr &&
        impl_->ctx_impl->device != VK_NULL_HANDLE) {
      VkDevice dev = impl_->ctx_impl->device;
      std::lock_guard<std::mutex> slock(impl_->slot_mutex);
      for (CommandSlot* slot : impl_->free_slots) {
        if (slot != nullptr && slot->ubo_buffer != VK_NULL_HANDLE) {
          vk_destroy_mapped_buffer(dev, slot->ubo_buffer, slot->ubo_memory, slot->ubo_mapped,
                                   slot->ubo_capacity);
        }
      }
    }
  } catch (...) {
    context_.trim_caches();
    return;
  }
  context_.trim_caches();
}

hal::IMaskRenderer* VulkanRenderer::mask_renderer() noexcept {
  if (!valid() || impl_ == nullptr) {
    return nullptr;
  }
  try {
    std::call_once(mask_once_, [this]() { mask_ = create_mask_renderer(); });
  } catch (...) {
    return nullptr;
  }
  return mask_.get();
}

hal::IVectorRenderer* VulkanRenderer::vector_renderer() noexcept {
  return (valid() && vector_renderer_ != nullptr) ? vector_renderer_.get() : nullptr;
}

VulkanBatchStats VulkanRenderer::batch_stats() const noexcept {
  if (impl_ == nullptr) {
    return {};
  }
  std::lock_guard<std::mutex> lock(impl_->batch_mutex);
  return impl_->stats;
}

void VulkanRenderer::reset_batch_stats() noexcept {
  if (impl_ == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(impl_->batch_mutex);
  impl_->stats = {};
}

}  // namespace yacut::platform::vulkan
