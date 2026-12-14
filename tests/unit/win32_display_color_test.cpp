// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/windows/win32_display_color.hpp"
#include "yacut/platform/windows/win32_surface.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/hal/renderer.hpp"
#if defined(YACUT_HAS_VULKAN) && defined(YACUT_HAS_WIN32_SURFACE)
#include "yacut/platform/vulkan/vulkan_renderer.hpp"
#endif
#include "support/test_framework.hpp"

namespace {

using yacut::platform::windows::DisplayColorLut3D;
using yacut::platform::windows::DisplayColorMatrix3x3;
using yacut::platform::windows::bake_display_lut3d_from_matrix;
using yacut::platform::windows::compute_display_color_from_icc;
using yacut::platform::windows::compute_display_color_from_primaries;

void write_be_u32(std::uint8_t* p, std::uint32_t v) noexcept {
  p[0] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
  p[1] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
  p[2] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
  p[3] = static_cast<std::uint8_t>(v & 0xFFU);
}

void write_s15fixed16(std::uint8_t* p, double val) noexcept {
  const auto fixed = static_cast<std::int32_t>(std::llround(val * 65536.0));
  write_be_u32(p, static_cast<std::uint32_t>(fixed));
}

// 构造合法的最小 RGB 矩阵型 ICC Profile（含 rXYZ / gXYZ / bXYZ 标签）。
std::vector<std::uint8_t> make_matrix_icc(double rx, double ry, double rz, double gx, double gy,
                                          double gz, double bx, double by, double bz) {
  const std::size_t tag_table_end = 132U + 3U * 12U;
  std::vector<std::uint8_t> buf(tag_table_end + 3U * 20U, 0);
  write_be_u32(buf.data(), static_cast<std::uint32_t>(buf.size()));
  std::memcpy(buf.data() + 16, "RGB ", 4);
  std::memcpy(buf.data() + 36, "acsp", 4);
  write_be_u32(buf.data() + 128, 3U);

  const char* tags[3] = {"rXYZ", "gXYZ", "bXYZ"};
  const double vals[3][3] = {{rx, ry, rz}, {gx, gy, gz}, {bx, by, bz}};
  for (std::size_t i = 0; i < 3; ++i) {
    const std::uint32_t offset = static_cast<std::uint32_t>(tag_table_end + i * 20U);
    std::uint8_t* entry = buf.data() + 132U + i * 12U;
    std::memcpy(entry, tags[i], 4);
    write_be_u32(entry + 4, offset);
    write_be_u32(entry + 8, 20U);

    std::uint8_t* data = buf.data() + offset;
    std::memcpy(data, "XYZ ", 4);
    write_s15fixed16(data + 8, vals[i][0]);
    write_s15fixed16(data + 12, vals[i][1]);
    write_s15fixed16(data + 16, vals[i][2]);
  }
  return buf;
}

}  // namespace

TEST(Win32DisplayColor, StandardSrgbPrimariesDisableExtraMatrix) {
  const DisplayColorMatrix3x3 m = compute_display_color_from_primaries(
      0.640, 0.330, 0.300, 0.600, 0.150, 0.060, 0.3127, 0.3290);
  EXPECT_FALSE(m.enabled);
}

TEST(Win32DisplayColor, DisplayP3PrimariesCompressSrgbRedAndPreserveGray) {
  const DisplayColorMatrix3x3 m = compute_display_color_from_primaries(
      0.680, 0.320, 0.265, 0.690, 0.150, 0.060, 0.3127, 0.3290);
  ASSERT_TRUE(m.enabled);

  // sRGB 纯红 (1, 0, 0) 映射到 Display P3 线性 RGB ≈ (0.8225, 0.0332, 0.0171)
  EXPECT_TRUE(std::abs(m.row0[0] - 0.8225F) < 0.01F);
  EXPECT_TRUE(std::abs(m.row1[0] - 0.0332F) < 0.01F);
  EXPECT_TRUE(std::abs(m.row2[0] - 0.0171F) < 0.01F);

  // 中性灰 (1, 1, 1) 保持不变（行和 == 1.0）
  EXPECT_TRUE(std::abs((m.row0[0] + m.row0[1] + m.row0[2]) - 1.0F) < 0.005F);
  EXPECT_TRUE(std::abs((m.row1[0] + m.row1[1] + m.row1[2]) - 1.0F) < 0.005F);
  EXPECT_TRUE(std::abs((m.row2[0] + m.row2[1] + m.row2[2]) - 1.0F) < 0.005F);
}

TEST(Win32DisplayColor, ParsesIccMatrixProfileAndRejectsInvalidData) {
  // 1) 标准 IEC sRGB ICC（D50-adapted）→ 应识别为标准 sRGB 并关闭额外矩阵
  const auto srgb_icc = make_matrix_icc(0.4360657, 0.2224884, 0.0139160, 0.3851471, 0.7168732,
                                        0.0970764, 0.1430664, 0.0606079, 0.7140961);
  EXPECT_FALSE(compute_display_color_from_icc(srgb_icc.data(), srgb_icc.size()).enabled);

  // 2) Display P3 ICC（D50-adapted）→ 启用广色域压缩矩阵
  const auto p3_icc = make_matrix_icc(0.5151215, 0.2411957, -0.0010529, 0.2919769, 0.6922455,
                                      0.0418854, 0.1571045, 0.0665741, 0.7840729);
  const DisplayColorMatrix3x3 m = compute_display_color_from_icc(p3_icc.data(), p3_icc.size());
  ASSERT_TRUE(m.enabled);
  EXPECT_TRUE(std::abs(m.row0[0] - 0.8225F) < 0.01F);
  EXPECT_TRUE(std::abs((m.row0[0] + m.row0[1] + m.row0[2]) - 1.0F) < 0.01F);
  EXPECT_TRUE(std::abs((m.row1[0] + m.row1[1] + m.row1[2]) - 1.0F) < 0.01F);
  EXPECT_TRUE(std::abs((m.row2[0] + m.row2[1] + m.row2[2]) - 1.0F) < 0.01F);

  // 3) 截断 / 无效数据安全返回未启用
  const std::uint8_t garbage[16] = {0};
  EXPECT_FALSE(compute_display_color_from_icc(garbage, sizeof(garbage)).enabled);
  EXPECT_FALSE(compute_display_color_from_icc(nullptr, 0).enabled);
}

TEST(Win32DisplayColor, Bakes3DLutFromDisplayP3MatrixAndSkipsIdentity) {
  // 1) 未启用矩阵（标准 sRGB）→ 返回无效 LUT（直通）
  const DisplayColorMatrix3x3 srgb = compute_display_color_from_primaries(
      0.640, 0.330, 0.300, 0.600, 0.150, 0.060, 0.3127, 0.3290);
  EXPECT_FALSE(bake_display_lut3d_from_matrix(srgb, 9U).valid());

  // 2) Display P3 矩阵 → 烘焙出有效 9×9×9 RGBA16_UNORM 3D LUT
  const DisplayColorMatrix3x3 p3 = compute_display_color_from_primaries(
      0.680, 0.320, 0.265, 0.690, 0.150, 0.060, 0.3127, 0.3290);
  const DisplayColorLut3D lut = bake_display_lut3d_from_matrix(p3, 9U);
  ASSERT_TRUE(lut.valid());
  EXPECT_EQ(lut.size, std::uint32_t{9});
  EXPECT_TRUE(lut.generation != 0U);

  auto sample = [&](std::uint32_t r, std::uint32_t g, std::uint32_t b) {
    const std::size_t idx =
        ((static_cast<std::size_t>(b) * 9U + g) * 9U + r) * 4U;
    return std::array<float, 3>{
        static_cast<float>((*lut.rgba16_unorm)[idx + 0]) / 65535.0F,
        static_cast<float>((*lut.rgba16_unorm)[idx + 1]) / 65535.0F,
        static_cast<float>((*lut.rgba16_unorm)[idx + 2]) / 65535.0F,
    };
  };

  // 纯黑 (0, 0, 0) 与纯白 (1, 1, 1) 保持不动
  const auto black = sample(0, 0, 0);
  EXPECT_TRUE(black[0] < 0.001F && black[1] < 0.001F && black[2] < 0.001F);
  const auto white = sample(8, 8, 8);
  EXPECT_TRUE(std::abs(white[0] - 1.0F) < 0.01F);
  EXPECT_TRUE(std::abs(white[1] - 1.0F) < 0.01F);
  EXPECT_TRUE(std::abs(white[2] - 1.0F) < 0.01F);

  // sRGB 纯红 (1, 0, 0) 经 P3 矩阵（线性约 0.8225, 0.0332, 0.0171）再 sRGB 编码后约 (0.917, 0.200, 0.135)
  const auto red = sample(8, 0, 0);
  EXPECT_TRUE(std::abs(red[0] - 0.917F) < 0.02F);
  EXPECT_TRUE(std::abs(red[1] - 0.200F) < 0.02F);
  EXPECT_TRUE(std::abs(red[2] - 0.135F) < 0.02F);
}

#if defined(YACUT_HAS_VULKAN) && defined(YACUT_HAS_WIN32_SURFACE)
TEST(Win32VulkanSurface, PresentsNativeTextureViaSwapchainAndCleansUpSafely) {
  using namespace yacut::hal;
  using yacut::platform::vulkan::VulkanContextOptions;
  using yacut::platform::vulkan::VulkanRenderer;
  using yacut::platform::windows::DesktopSurfaceConfig;
  using yacut::platform::windows::DesktopVideoSurface;

  VulkanContextOptions vk_opts;
  vk_opts.required_instance_extensions = {"VK_KHR_surface", "VK_KHR_win32_surface"};
  vk_opts.optional_instance_extensions = {"VK_EXT_swapchain_colorspace"};
  vk_opts.enable_swapchain = true;
  auto vk_renderer = std::make_shared<VulkanRenderer>(vk_opts);
  if (!vk_renderer->valid() || !vk_renderer->vulkan_context().swapchain_supported()) {
    return;
  }

  DesktopSurfaceConfig cfg;
  cfg.width = 160;
  cfg.height = 90;
  cfg.title = L"YACut Vulkan Surface Test";
  cfg.prefer_vulkan = true;

  DesktopVideoSurface surface(cfg);
  ASSERT_TRUE(surface.create().ok());
  ASSERT_TRUE(surface.attach_renderer(vk_renderer));
  EXPECT_TRUE(surface.using_vulkan());

  RenderRequest rreq;
  rreq.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::bgra8, 160, 90};
  rreq.output_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr,
                                MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8};
  auto rendered = yacut::core::sync_wait(
      vk_renderer->compositor_renderer()->render(rreq, yacut::core::VideoToken{}));
  ASSERT_TRUE(rendered.has_value());

  ASSERT_TRUE(surface.present(yacut::core::VideoToken{}, rendered.value().frame).ok());
  EXPECT_EQ(surface.presented(), std::uint64_t{1});

  surface.detach_renderer();
  EXPECT_FALSE(surface.using_vulkan());
  vk_renderer->reset_pools();
  surface.close();
  EXPECT_EQ(surface.run_message_loop(), 0);
}

TEST(Win32VulkanSurface, RendererOutlivesSwapchainWhenExternalOwnerDropsFirst) {
  using namespace yacut::hal;
  using yacut::platform::vulkan::VulkanContextOptions;
  using yacut::platform::vulkan::VulkanRenderer;
  using yacut::platform::windows::DesktopSurfaceConfig;
  using yacut::platform::windows::DesktopVideoSurface;

  VulkanContextOptions vk_opts;
  vk_opts.required_instance_extensions = {"VK_KHR_surface", "VK_KHR_win32_surface"};
  vk_opts.optional_instance_extensions = {"VK_EXT_swapchain_colorspace"};
  vk_opts.enable_swapchain = true;
  auto vk_renderer = std::make_shared<VulkanRenderer>(vk_opts);
  if (!vk_renderer->valid() || !vk_renderer->vulkan_context().swapchain_supported()) {
    return;
  }

  DesktopSurfaceConfig cfg;
  cfg.width = 160;
  cfg.height = 90;
  cfg.title = L"YACut Vulkan Reverse Lifetime Test";
  cfg.prefer_vulkan = true;

  DesktopVideoSurface surface(cfg);
  ASSERT_TRUE(surface.create().ok());
  ASSERT_TRUE(surface.attach_renderer(vk_renderer));
  EXPECT_TRUE(surface.using_vulkan());

  RenderRequest rreq;
  rreq.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::bgra8, 160, 90};
  rreq.output_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr,
                                MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8};
  auto rendered = yacut::core::sync_wait(
      vk_renderer->compositor_renderer()->render(rreq, yacut::core::VideoToken{}));
  ASSERT_TRUE(rendered.has_value());
  ASSERT_TRUE(surface.present(yacut::core::VideoToken{}, rendered.value().frame).ok());
  rendered.value().frame.reset();

  // 模拟外部持有者（如 YACutEditor）先于 DesktopVideoSurface 析构：
  // 窗口内部持有的 vulkan_renderer_owner 强引用保活 VkDevice/VkInstance，
  // 直至 WM_DESTROY/析构先销毁 SwapChain 再释放 VkDevice，零崩溃。
  std::weak_ptr<VulkanRenderer> weak_renderer = vk_renderer;
  vk_renderer.reset();
  EXPECT_FALSE(weak_renderer.expired());

  surface.close();
  EXPECT_EQ(surface.run_message_loop(), 0);
  EXPECT_TRUE(weak_renderer.expired());
}
#endif
