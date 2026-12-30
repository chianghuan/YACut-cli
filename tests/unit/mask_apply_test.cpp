// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/executor/inline_executor.hpp"
#include "yacut/core/executor/serial_executor.hpp"
#include "yacut/core/layer_geometry.hpp"
#include "yacut/core/platform/atomic_file.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/core/runtime/render_plan_executor.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/draft/draft_validator.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/platform/common/cpu_renderer.hpp"

#if defined(__APPLE__)
#include "yacut/platform/apple/apple_backends.hpp"
#include "yacut/platform/apple/metal_renderer.hpp"
#endif

#if defined(YACUT_TEST_HAS_VULKAN)
#include "yacut/platform/vulkan/vulkan_renderer.hpp"
#endif

namespace {

using namespace std::chrono_literals;
using namespace yacut;

core::FrameRef make_cpu_bgra_frame(hal::IGpuContext& context, std::uint32_t width,
                                   std::uint32_t height,
                                   const std::function<void(std::uint32_t x, std::uint32_t y,
                                                            std::uint8_t out_bgra[4])>& fill) {
  core::BufferHandle h =
      context
          .texture_pool(
              hal::TextureDescriptor{hal::TextureKind::cpu_buffer, hal::PixelFormat::bgra8, width,
                                     height})
          .acquire();
  if (!h.valid()) {
    return {};
  }
  auto* tex = h.as<hal::GpuTexture>();
  tex->color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                              hal::MatrixCoefficients::identity, hal::ColorRange::full,
                              hal::BitDepth::bit8, hal::AlphaMode::premultiplied};
  auto* px = static_cast<std::uint8_t*>(const_cast<void*>(tex->native_texture));
  for (std::uint32_t y = 0; y < height; ++y) {
    for (std::uint32_t x = 0; x < width; ++x) {
      fill(x, y, px + (static_cast<std::size_t>(y) * width + x) * 4U);
    }
  }
  return core::FrameRef(std::move(h));
}

class LocalFsOpener final : public draft::AssetOpener {
 public:
  core::Status open(std::string_view, std::string_view path) override {
    std::error_code ec;
    const std::filesystem::path p = core::utf8_to_path(path);
    if ((!std::filesystem::is_regular_file(p, ec) && !std::filesystem::is_directory(p, ec)) || ec) {
      return core::ErrorCode::container_open_failed;
    }
    return {};
  }
};

std::filesystem::path make_mask_test_dir(std::string_view name) {
  std::filesystem::path base = std::filesystem::temp_directory_path();
  if (const char* env_dir = std::getenv("YACUT_TEST_OUTPUT_DIR");
      env_dir != nullptr && *env_dir != '\0') {
    base = core::utf8_to_path(env_dir);
  }
  const std::filesystem::path dir = base / "mask_apply_tests" / core::utf8_to_path(name);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);
  return dir;
}

void write_solid_bmp(const std::filesystem::path& path, std::uint32_t width, std::uint32_t height,
                     std::uint8_t r, std::uint8_t g, std::uint8_t b) {
  const std::uint32_t row_stride = ((width * 3U + 3U) / 4U) * 4U;
  const std::uint32_t img_bytes = row_stride * height;
  const std::uint32_t file_size = 54U + img_bytes;
  std::vector<std::uint8_t> buf(file_size, 0U);
  buf[0] = 'B';
  buf[1] = 'M';
  auto put_u32 = [&](std::size_t off, std::uint32_t v) {
    buf[off + 0] = static_cast<std::uint8_t>(v & 0xFFU);
    buf[off + 1] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
    buf[off + 2] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
    buf[off + 3] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
  };
  auto put_u16 = [&](std::size_t off, std::uint16_t v) {
    const std::uint32_t vu = static_cast<std::uint32_t>(v);
    buf[off + 0] = static_cast<std::uint8_t>(vu & 0xFFU);
    buf[off + 1] = static_cast<std::uint8_t>((vu >> 8U) & 0xFFU);
  };
  put_u32(2, file_size);
  put_u32(10, 54U);
  put_u32(14, 40U);
  put_u32(18, width);
  put_u32(22, height);
  put_u16(26, 1U);
  put_u16(28, 24U);
  put_u32(34, img_bytes);
  for (std::uint32_t y = 0; y < height; ++y) {
    std::uint8_t* row = buf.data() + 54U + static_cast<std::size_t>(y) * row_stride;
    for (std::uint32_t x = 0; x < width; ++x) {
      row[x * 3U + 0] = b;
      row[x * 3U + 1] = g;
      row[x * 3U + 2] = r;
    }
  }
  std::ofstream out(path, std::ios::binary);
  out.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
}

std::filesystem::path bundled_bold_font_path() {
  return std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "fonts" /
         "DejaVuSans-Bold.ttf";
}

std::filesystem::path retro_prism_yafx_path() {
  return std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "packages" /
         "retro_prism.yafx";
}

std::unique_ptr<editor::YACutEditor> create_test_editor(const std::filesystem::path& root,
                                                        bool prefer_gpu) {
  editor::EditorConfig cfg;
  cfg.resource_root = core::path_to_utf8(root);
  cfg.asset_opener = std::make_shared<LocalFsOpener>();
  cfg.fps = core::RationalFps{30, 1};
  cfg.prefer_gpu = prefer_gpu;
  if (!prefer_gpu) {
    cfg.working_precision = editor::WorkingPrecision::bit8;
  }
  auto created = editor::YACutEditor::create(std::move(cfg));
  if (!created) {
    return nullptr;
  }
  if (prefer_gpu) {
#if defined(__APPLE__)
    static_cast<void>(platform::apple::register_apple_backends(created.value()->backends()));
#endif
  }
  return std::move(created.value());
}

bool has_issue(const draft::ValidationReport& report, draft::ValidationSeverity sev,
               std::string_view code, std::string_view path = {}) {
  return std::any_of(report.issues.begin(), report.issues.end(),
                     [&](const draft::ValidationIssue& issue) {
                       if (issue.severity != sev || issue.code != code) {
                         return false;
                       }
                       return path.empty() || issue.path == path;
                     });
}

struct PixelRegionStats {
  std::size_t count = 0;
  double sum_x = 0.0;
  double sum_y = 0.0;
  std::uint32_t min_x = UINT32_MAX;
  std::uint32_t min_y = UINT32_MAX;
  std::uint32_t max_x = 0;
  std::uint32_t max_y = 0;

  double centroid_x() const noexcept {
    return count > 0 ? (sum_x / static_cast<double>(count)) : 0.0;
  }
  double centroid_y() const noexcept {
    return count > 0 ? (sum_y / static_cast<double>(count)) : 0.0;
  }
};

PixelRegionStats measure_matching_pixels(
    const editor::GrabbedFrame& frame,
    const std::function<bool(std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a)>&
        pred) {
  PixelRegionStats st;
  for (std::uint32_t y = 0; y < frame.height; ++y) {
    const std::uint8_t* row = frame.pixels.data() + static_cast<std::size_t>(y) * frame.stride;
    for (std::uint32_t x = 0; x < frame.width; ++x) {
      const std::uint8_t b = row[x * 4U + 0U];
      const std::uint8_t g = row[x * 4U + 1U];
      const std::uint8_t r = row[x * 4U + 2U];
      const std::uint8_t a = row[x * 4U + 3U];
      if (pred(r, g, b, a)) {
        ++st.count;
        st.sum_x += static_cast<double>(x);
        st.sum_y += static_cast<double>(y);
        st.min_x = std::min(st.min_x, x);
        st.min_y = std::min(st.min_y, y);
        st.max_x = std::max(st.max_x, x);
        st.max_y = std::max(st.max_y, y);
      }
    }
  }
  return st;
}

void verify_gpu_mask_modes_and_hdr(hal::IRenderer& renderer) {
  hal::IMaskRenderer* mask_renderer = renderer.mask_renderer();
  hal::IColorConvertRenderer* cc_renderer = renderer.color_convert_renderer();
  hal::ICompositorRenderer* comp_renderer = renderer.compositor_renderer();
  ASSERT_TRUE(mask_renderer != nullptr);
  ASSERT_TRUE(cc_renderer != nullptr);
  ASSERT_TRUE(comp_renderer != nullptr);

  const hal::ColorInfo kLinearF16{hal::ColorPrimaries::bt709, hal::TransferFunction::linear,
                                  hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                  hal::BitDepth::float16, hal::AlphaMode::premultiplied};

  // 上传 4x4 直通线性数据纹理到 RGBA16F：利用 ColorConvert (TransferFunction::linear -> linear)。
  auto make_linear_rgba16f = [&](std::uint8_t r, std::uint8_t g, std::uint8_t b,
                                 std::uint8_t a) -> core::FrameRef {
    std::vector<std::uint8_t> raw(std::size_t{4} * 4U * 4U, 0U);
    for (std::size_t i = 0; i < 16U; ++i) {
      raw[i * 4U + 0U] = b;
      raw[i * 4U + 1U] = g;
      raw[i * 4U + 2U] = r;
      raw[i * 4U + 3U] = a;
    }
    hal::ExternalTexture ext;
    ext.native_handle = raw.data();
    ext.kind = hal::TextureKind::cpu_buffer;
    ext.format = hal::PixelFormat::bgra8;
    ext.width = 4;
    ext.height = 4;
    ext.color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::linear,
                               hal::MatrixCoefficients::identity, hal::ColorRange::full,
                               hal::BitDepth::bit8, hal::AlphaMode::straight};
    auto imported = renderer.context().import_texture(ext);
    if (!imported) return {};
    hal::ColorConvertRequest creq;
    creq.input = imported.value().frame;
    creq.output_width = 4;
    creq.output_height = 4;
    creq.output_format = hal::PixelFormat::rgba16f;
    creq.output_color = kLinearF16;
    auto converted = core::sync_wait(cc_renderer->render(creq, core::VideoToken{}));
    return converted ? converted.value().frame : core::FrameRef{};
  };

  // 1) 通过 3 层 BlendMode::add 叠加构造确定性 > 1.0 的线性 HDR RGBA16F 内容纹理：
  //    每层 R=1.0, G=128/255 (~0.502), B=64/255 (~0.251), A=1.0 -> 叠加后 R=3.0, G~1.506, B~0.753, A=1.0！
  core::FrameRef base_hdr_unit = make_linear_rgba16f(255, 128, 64, 255);
  ASSERT_TRUE(base_hdr_unit.valid());
  std::array<hal::RenderLayer, 3> add_layers{};
  for (std::size_t i = 0; i < 3U; ++i) {
    add_layers[i].texture = base_hdr_unit;
    add_layers[i].opacity = 1.0F;
    add_layers[i].blend = (i == 0U) ? hal::BlendMode::source_over : hal::BlendMode::add;
  }
  hal::RenderRequest add_req;
  add_req.layers = add_layers;
  add_req.output =
      hal::TextureDescriptor{hal::TextureKind::native_texture, hal::PixelFormat::rgba16f, 4, 4};
  add_req.output_color = kLinearF16;
  auto hdr_comp = core::sync_wait(comp_renderer->render(add_req, core::VideoToken{}));
  ASSERT_TRUE(hdr_comp.has_value());
  core::FrameRef hdr_content = hdr_comp.value().frame;
  ASSERT_TRUE(hdr_content.valid());

  // 蒙版纹理：Straight R=1.0, G=0.0, B=0.0, A=128/255 (~0.50196)
  // 预乘后 M = (0.50196, 0.0, 0.0, 0.50196)，Luma = 0.2126 * 0.50196 ≈ 0.10672。
  core::FrameRef matte_half = make_linear_rgba16f(255, 0, 0, 128);
  ASSERT_TRUE(matte_half.valid());

  const float expected_alpha = 128.0F / 255.0F;
  const float expected_luma = 0.2126F * expected_alpha;

  struct ModeExpectation {
    hal::MaskMode mode;
    float weight;
  };
  const std::array<ModeExpectation, 4> cases{{
      {hal::MaskMode::alpha, expected_alpha},
      {hal::MaskMode::inv_alpha, 1.0F - expected_alpha},
      {hal::MaskMode::luma, expected_luma},
      {hal::MaskMode::inv_luma, 1.0F - expected_luma},
  }};

  for (const ModeExpectation& tc : cases) {
    hal::MaskApplyRequest mreq;
    mreq.content.texture = hdr_content;
    mreq.content.opacity = 1.0F;
    mreq.matte.texture = matte_half;
    mreq.matte.opacity = 1.0F;
    mreq.mode = tc.mode;
    mreq.output =
        hal::TextureDescriptor{hal::TextureKind::native_texture, hal::PixelFormat::rgba16f, 4, 4};
    mreq.output_color = kLinearF16;

    auto res = core::sync_wait(mask_renderer->render(mreq, core::VideoToken{}));
    ASSERT_TRUE(res.has_value());
    ASSERT_TRUE(res.value().frame.valid());

    // 通过在 RGBA16F 线性合成器中施加 0.25x 曝光衰减后再线性回读至 BGRA8，精确还原 [0, 4.0] 范围内的
    // 真实 RGBA16F 线性浮点值：若 MaskApplyOp 误将 > 1.0 的 HDR 值截断至 <= 1.0，还原值将 <= 1.0！
    hal::RenderLayer probe_layer;
    probe_layer.texture = res.value().frame;
    probe_layer.opacity = 0.25F;
    probe_layer.blend = hal::BlendMode::source_over;
    hal::RenderRequest probe_req;
    probe_req.layers = std::span<const hal::RenderLayer>(&probe_layer, 1);
    probe_req.output =
        hal::TextureDescriptor{hal::TextureKind::native_texture, hal::PixelFormat::rgba16f, 4, 4};
    probe_req.output_color = kLinearF16;
    probe_req.clear_transparent = true;
    auto probed = core::sync_wait(comp_renderer->render(probe_req, core::VideoToken{}));
    ASSERT_TRUE(probed.has_value());

    std::vector<std::uint8_t> rb_bytes(std::size_t{4} * 4U * 4U, 0U);
    hal::ReadbackTarget rb{
        .data = rb_bytes.data(),
        .stride = 16U,
        .width = 4U,
        .height = 4U,
        .format = hal::PixelFormat::bgra8,
        .output_color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::linear,
                                       hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                       hal::BitDepth::bit8, hal::AlphaMode::premultiplied},
    };
    ASSERT_TRUE(renderer.context().readback(probed.value().frame, rb).ok());

    const float out_b = (static_cast<float>(rb_bytes[0]) / 255.0F) * 4.0F;
    const float out_g = (static_cast<float>(rb_bytes[1]) / 255.0F) * 4.0F;
    const float out_r = (static_cast<float>(rb_bytes[2]) / 255.0F) * 4.0F;
    const float out_a = (static_cast<float>(rb_bytes[3]) / 255.0F) * 4.0F;

    // 铁律校验：HDR R=3.0 * w 绝不被截断到 [0, 1]（例如 alpha=0.5 时 out_r ≈ 1.506 > 1.0，
    // inv_luma 时 out_r ≈ 2.680 > 2.5）！
    EXPECT_NEAR(out_r, 3.0F * tc.weight, 0.04F);
    EXPECT_NEAR(out_g, (3.0F * (128.0F / 255.0F)) * tc.weight, 0.04F);
    EXPECT_NEAR(out_b, (3.0F * (64.0F / 255.0F)) * tc.weight, 0.04F);
    EXPECT_NEAR(out_a, 1.0F * tc.weight, 0.03F);
    if (tc.mode == hal::MaskMode::alpha || tc.mode == hal::MaskMode::inv_luma) {
      EXPECT_TRUE(out_r > 1.35F);
    }
  }
}

}  // namespace

TEST(MaskApply, CpuRendererFourModesPrecisionAndCanvasTransformAlignment) {
  platform::common::DesktopCpuRenderer cpu;
  ASSERT_TRUE(cpu.mask_renderer() != nullptr);

  // Content: 8x8 纯白不透明 (200, 150, 100, 255) (B=200, G=150, R=100, A=255)
  core::FrameRef content = make_cpu_bgra_frame(
      cpu.context(), 8, 8, [](std::uint32_t, std::uint32_t, std::uint8_t px[4]) {
        px[0] = 200U;
        px[1] = 150U;
        px[2] = 100U;
        px[3] = 255U;
      });
  // Matte: 4x4 紧凑纹理，Premultiplied (B=40, G=120, R=200, A=160)
  // Luma = (0.2126*200 + 0.7152*120 + 0.0722*40) / 255 = (42.52 + 85.824 + 2.888) / 255 = 131.232 / 255 ≈ 0.514635
  core::FrameRef matte = make_cpu_bgra_frame(
      cpu.context(), 4, 4, [](std::uint32_t, std::uint32_t, std::uint8_t px[4]) {
        px[0] = 40U;
        px[1] = 120U;
        px[2] = 200U;
        px[3] = 160U;
      });
  ASSERT_TRUE(content.valid() && matte.valid());

  // 将 4x4 matte 放置在 8x8 画布右下角 [4, 8) x [4, 8)（平移 +4, +4，1:1 尺寸）：
  // 画布左上角 (1, 1) 位于 matte 边界之外，右下角 (6, 6) 位于 matte 内部。
  hal::RenderLayer content_layer;
  content_layer.texture = content;
  content_layer.opacity = 0.8F;

  hal::RenderLayer matte_layer;
  matte_layer.texture = matte;
  matte_layer.transform = {1.0F, 0.0F, 0.0F, 0.0F,
                           0.0F, 1.0F, 0.0F, 0.0F,
                           0.0F, 0.0F, 1.0F, 0.0F,
                           4.0F, 4.0F, 0.0F, 1.0F};
  matte_layer.opacity = 0.75F;

  const float eff_alpha = (160.0F / 255.0F) * 0.75F;
  const float eff_luma =
      ((0.2126F * 200.0F + 0.7152F * 120.0F + 0.0722F * 40.0F) / 255.0F) * 0.75F;

  struct Case {
    hal::MaskMode mode;
    float w_inside;
    float w_outside;
  };
  const std::array<Case, 4> cases{{
      {hal::MaskMode::alpha, eff_alpha, 0.0F},
      {hal::MaskMode::inv_alpha, 1.0F - eff_alpha, 1.0F},
      {hal::MaskMode::luma, eff_luma, 0.0F},
      {hal::MaskMode::inv_luma, 1.0F - eff_luma, 1.0F},
  }};

  for (const Case& tc : cases) {
    hal::MaskApplyRequest req;
    req.content = content_layer;
    req.matte = matte_layer;
    req.mode = tc.mode;
    req.output =
        hal::TextureDescriptor{hal::TextureKind::cpu_buffer, hal::PixelFormat::bgra8, 8, 8};

    auto res = core::sync_wait(cpu.mask_renderer()->render(req, core::VideoToken{}));
    ASSERT_TRUE(res.has_value());
    const auto* out_tex = res.value().frame.as<hal::GpuTexture>();
    ASSERT_TRUE(out_tex != nullptr);
    const auto* px = static_cast<const std::uint8_t*>(out_tex->native_texture);

    const std::uint8_t* outside = px + (std::size_t{1} * 8U + 1U) * 4U;
    const std::uint8_t* inside = px + (std::size_t{6} * 8U + 6U) * 4U;

    EXPECT_NEAR(outside[0], static_cast<int>(std::lround(200.0F * 0.8F * tc.w_outside)), 1);
    EXPECT_NEAR(outside[1], static_cast<int>(std::lround(150.0F * 0.8F * tc.w_outside)), 1);
    EXPECT_NEAR(outside[2], static_cast<int>(std::lround(100.0F * 0.8F * tc.w_outside)), 1);
    EXPECT_NEAR(outside[3], static_cast<int>(std::lround(255.0F * 0.8F * tc.w_outside)), 1);

    EXPECT_NEAR(inside[0], static_cast<int>(std::lround(200.0F * 0.8F * tc.w_inside)), 1);
    EXPECT_NEAR(inside[1], static_cast<int>(std::lround(150.0F * 0.8F * tc.w_inside)), 1);
    EXPECT_NEAR(inside[2], static_cast<int>(std::lround(100.0F * 0.8F * tc.w_inside)), 1);
    EXPECT_NEAR(inside[3], static_cast<int>(std::lround(255.0F * 0.8F * tc.w_inside)), 1);
  }
  cpu.reset_pools();
}

TEST(MaskApply, NativeGpuFourModesPrecisionAndRgba16fHdrPreservation) {
  bool tested_gpu = false;
#if defined(__APPLE__)
  {
    platform::apple::MetalRenderer metal;
    if (metal.valid()) {
      verify_gpu_mask_modes_and_hdr(metal);
      metal.reset_pools();
      tested_gpu = true;
    }
  }
#endif
#if defined(YACUT_TEST_HAS_VULKAN)
  {
    platform::vulkan::VulkanRenderer vulkan;
    if (vulkan.valid()) {
      verify_gpu_mask_modes_and_hdr(vulkan);
      vulkan.reset_pools();
      tested_gpu = true;
    }
  }
#endif
  (void)tested_gpu;
#if defined(__APPLE__)
  EXPECT_TRUE(tested_gpu);
#endif
}

TEST(MaskApply, SharedGuideTrackMatteEvaluatesExactlyOncePerFrame) {
  constexpr std::string_view kDraftJson = R"json({
    "version": 1,
    "canvas": {"width": 640, "height": 360},
    "assets": {
      "bg1": "bg1.bmp",
      "bg2": "bg2.bmp"
    },
    "tracks": [
      {
        "id": "v_a",
        "kind": "video",
        "matte": {"track": "v_shared_guide", "mode": "alpha"},
        "clips": [
          {"id": "ca", "type": "image", "asset": "bg1", "timeline": {"start": 0, "end": 3000}}
        ]
      },
      {
        "id": "v_b",
        "kind": "video",
        "matte": {"track": "v_shared_guide", "mode": "inv_alpha"},
        "clips": [
          {"id": "cb", "type": "image", "asset": "bg2", "timeline": {"start": 0, "end": 3000}}
        ]
      },
      {
        "id": "v_shared_guide",
        "kind": "video",
        "guide": true,
        "clips": [
          {
            "id": "c_mask",
            "type": "text",
            "text": "MASK",
            "font_family": "DejaVu Sans",
            "timeline": {"start": 0, "end": 3000}
          }
        ]
      }
    ]
  })json";

  const draft::ValidationReport validation = draft::validate_draft_json(kDraftJson);
  EXPECT_TRUE(validation.ok());

  const std::filesystem::path dir = make_mask_test_dir("shared_guide_memo");
  write_solid_bmp(dir / "bg1.bmp", 64, 64, 255, 0, 0);
  write_solid_bmp(dir / "bg2.bmp", 64, 64, 0, 255, 0);

  LocalFsOpener opener;
  draft::PathResolver paths(core::path_to_utf8(dir));
  draft::DraftIdRegistry registry;
  auto loaded = draft::load_draft(kDraftJson, paths, opener, &registry);
  ASSERT_TRUE(loaded.has_value());

  core::SequenceSpec spec;
  spec.timeline = std::make_shared<const core::Timeline>(loaded.value().timeline);
  spec.canvas_width = loaded.value().canvas_width;
  spec.canvas_height = loaded.value().canvas_height;
  spec.track_modifiers = loaded.value().track_modifiers;
  spec.clip_effects = loaded.value().clip_effects;

  const core::RenderPlan plan =
      core::build_render_plan(spec, 1000ms, &loaded.value().effect_params);
  ASSERT_TRUE(core::validate_render_plan(plan));

  int text_render_nodes = 0;
  int mask_apply_nodes = 0;
  std::vector<core::NodeId> matte_input_nodes;
  for (const core::RenderNode& node : plan.nodes) {
    if (std::holds_alternative<core::TextRenderOp>(node.op)) {
      ++text_render_nodes;
    } else if (std::holds_alternative<core::MaskApplyOp>(node.op)) {
      ++mask_apply_nodes;
      ASSERT_EQ(node.inputs.size(), std::size_t{2});
      matte_input_nodes.push_back(node.inputs[1].node);
    }
  }
  // 1) 共享的 guide 轨在 RenderPlan 中只能编译出 1 个 TextRenderOp，且两个 MaskApplyOp 必须指向同一上游 NodeId！
  EXPECT_EQ(text_render_nodes, 1);
  EXPECT_EQ(mask_apply_nodes, 2);
  ASSERT_EQ(matte_input_nodes.size(), std::size_t{2});
  EXPECT_EQ(matte_input_nodes[0], matte_input_nodes[1]);

  // 2) guide: true 轨道绝不直接进入根 CompositorOp（根 CompositorOp 只有 v_a 与 v_b 2 层，且均标记 is_transition_output）。
  const auto& root_comp = std::get<core::CompositorOp>(plan.nodes[plan.root].op);
  ASSERT_EQ(root_comp.layers.size(), std::size_t{2});
  EXPECT_TRUE(root_comp.layers[0].is_transition_output);
  EXPECT_TRUE(root_comp.layers[1].is_transition_output);

  // 3) 实际执行 execute_render_plan：验证共享蒙版源算子在单帧内严格只求值 1 次！
  core::InlineExecutor inline_exec;
  core::SerialExecutor serial_exec(inline_exec);
  core::FrameBufferPool tag_pool(core::byte_buffer_traits(sizeof(std::uint32_t)), 16);

  class CountingEvaluator final : public core::IRenderNodeEvaluator {
   public:
    CountingEvaluator(core::Executor& exec, core::FrameBufferPool& pool)
        : exec_(exec), pool_(pool) {}
    core::Executor& executor_for(const core::RenderNode&) noexcept override { return exec_; }
    core::Task<core::NodeOutputs> evaluate(const core::RenderNode& node,
                                           const std::vector<core::EvaluatedInput>&,
                                           const core::VideoToken&) override {
      std::lock_guard<std::mutex> lock(mu_);
      ++counts_[node.id];
      if (std::holds_alternative<core::TextRenderOp>(node.op)) {
        ++text_evals_;
      }
      core::BufferHandle h = pool_.acquire();
      *static_cast<std::uint32_t*>(h.data()) = node.id + 1U;
      co_return core::NodeOutputs::single(core::FrameRef(std::move(h)));
    }
    int text_evals() const { return text_evals_; }
    int count(core::NodeId id) const {
      const auto it = counts_.find(id);
      return it == counts_.end() ? 0 : it->second;
    }

   private:
    core::Executor& exec_;
    core::FrameBufferPool& pool_;
    std::mutex mu_;
    std::unordered_map<core::NodeId, int> counts_;
    int text_evals_ = 0;
  };

  CountingEvaluator evaluator(serial_exec, tag_pool);
  core::VideoToken token;
  token.timeline_ts = 1000ms;
  const core::VideoResult exec_res =
      core::sync_wait(core::execute_render_plan(plan, token, evaluator, serial_exec));
  ASSERT_EQ(exec_res.status, core::ExecStatus::ok);
  EXPECT_EQ(evaluator.text_evals(), 1);
  EXPECT_EQ(evaluator.count(matte_input_nodes[0]), 1);
}

TEST(MaskApply, TextMattePunchOutAlignsWithCanvasTransformAndHotUpdatesViaL1Params) {
  const std::filesystem::path font_src = bundled_bold_font_path();
  ASSERT_TRUE(std::filesystem::is_regular_file(font_src));

  const std::filesystem::path dir = make_mask_test_dir("text_matte_alignment_and_l1");
  std::filesystem::copy_file(font_src, dir / "bold.ttf",
                             std::filesystem::copy_options::overwrite_existing);
  write_solid_bmp(dir / "blue.bmp", 320, 180, 0, 0, 240);
  write_solid_bmp(dir / "red.bmp", 320, 180, 240, 0, 0);

  // 对照草稿：把同一带描边、平移 (x=0.22, y=-0.18) 与缩放 (scale=1.3) 的紧凑大字直接画在蓝底上，
  // 测量大字在画布空间真实的几何质心，与 Track Matte 镂空（inv_alpha / alpha）质心做像素级严格比对！
  constexpr std::string_view kDirectRefDraft = R"json({
    "version": 1,
    "canvas": {"width": 320, "height": 180},
    "assets": {
      "blue": "blue.bmp",
      "f_bold": {"path": "bold.ttf", "kind": "font", "font_family": "TestBold", "license_ack": true}
    },
    "tracks": [
      {
        "id": "v_bg",
        "kind": "video",
        "clips": [
          {"id": "c_bg", "type": "image", "asset": "blue", "timeline": {"start": 0, "end": 3000}}
        ]
      },
      {
        "id": "v_txt",
        "kind": "video",
        "clips": [
          {
            "id": "c_txt",
            "type": "text",
            "text": "H",
            "font_asset": "f_bold",
            "timeline": {"start": 0, "end": 3000}
          }
        ]
      }
    ],
    "params": {
      "clips": {
        "c_txt": {
          "x": 0.22,
          "y": -0.18,
          "scale": 1.3,
          "text_style": {
            "font_size": 72.0,
            "color": "#FF0000FF",
            "stroke_color": "#FF0000FF",
            "stroke_width": 8.0
          }
        }
      }
    }
  })json";

  // 被测跨轨遮罩草稿：红层 (v_fg) 使用隐身文字轨 (v_mask, guide: true) 做 alpha 镂空叠在蓝底 (v_bg) 上，
  // 且 v_mask 仅在 [1000, 2000) 活跃，顺带验证 [0, 1000) 空蒙版退化规则与 L1 update_params() 零 rebuild 热更！
  constexpr std::string_view kMatteDraft = R"json({
    "version": 1,
    "canvas": {"width": 320, "height": 180},
    "assets": {
      "blue": "blue.bmp",
      "red": "red.bmp",
      "f_bold": {"path": "bold.ttf", "kind": "font", "font_family": "TestBold", "license_ack": true}
    },
    "tracks": [
      {
        "id": "v_bg",
        "kind": "video",
        "clips": [
          {"id": "c_bg", "type": "image", "asset": "blue", "timeline": {"start": 0, "end": 3000}}
        ]
      },
      {
        "id": "v_fg",
        "kind": "video",
        "matte": {"track": "v_mask", "mode": "alpha"},
        "clips": [
          {"id": "c_fg", "type": "image", "asset": "red", "timeline": {"start": 0, "end": 3000}}
        ]
      },
      {
        "id": "v_mask",
        "kind": "video",
        "guide": true,
        "clips": [
          {
            "id": "c_txt",
            "type": "text",
            "text": "H",
            "font_asset": "f_bold",
            "timeline": {"start": 1000, "end": 2000}
          }
        ]
      }
    ],
    "params": {
      "clips": {
        "c_txt": {
          "x": 0.22,
          "y": -0.18,
          "scale": 1.3,
          "text_style": {
            "font_size": 72.0,
            "color": "#FFFFFFFF",
            "stroke_color": "#FFFFFFFF",
            "stroke_width": 8.0
          }
        }
      }
    }
  })json";

  EXPECT_TRUE(draft::validate_draft_json(kMatteDraft).ok());

  for (const bool use_gpu : {false, true}) {
    auto ref_ed = create_test_editor(dir, use_gpu);
    auto mat_ed = create_test_editor(dir, use_gpu);
    ASSERT_TRUE(ref_ed != nullptr && mat_ed != nullptr);
    ASSERT_TRUE(ref_ed->load(kDirectRefDraft).ok());
    ASSERT_TRUE(mat_ed->load(kMatteDraft).ok());
    ASSERT_TRUE(ref_ed->attach_grabber().ok());
    ASSERT_TRUE(mat_ed->attach_grabber().ok());

    auto is_red_pixel = [](std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t) {
      return r > 150U && b < 100U && g < 60U;
    };

    // 1) t = 500ms（蒙版轨无活跃片段）：alpha 模式下 w ≡ 0，全画布应为纯蓝底（0 个红像素）。
    auto before_matte = mat_ed->grabber().grab(500ms);
    ASSERT_TRUE(before_matte.has_value());
    const PixelRegionStats empty_stats = measure_matching_pixels(before_matte.value(), is_red_pixel);
    EXPECT_EQ(empty_stats.count, std::size_t{0});

    // 2) t = 1500ms（蒙版文字活跃）：测量镂空红字像素区，必须与直接合成参考帧的文字质心与包围盒严格对齐！
    auto ref_frame = ref_ed->grabber().grab(1500ms);
    auto mat_frame = mat_ed->grabber().grab(1500ms);
    ASSERT_TRUE(ref_frame.has_value() && mat_frame.has_value());

    const PixelRegionStats ref_stats = measure_matching_pixels(ref_frame.value(), is_red_pixel);
    const PixelRegionStats mat_stats = measure_matching_pixels(mat_frame.value(), is_red_pixel);
    ASSERT_TRUE(ref_stats.count > 400U);
    ASSERT_TRUE(mat_stats.count > 400U);
    EXPECT_NEAR(mat_stats.centroid_x(), ref_stats.centroid_x(), 1.0);
    EXPECT_NEAR(mat_stats.centroid_y(), ref_stats.centroid_y(), 1.0);
    EXPECT_NEAR(static_cast<double>(mat_stats.min_x), static_cast<double>(ref_stats.min_x), 1.0);
    EXPECT_NEAR(static_cast<double>(mat_stats.max_x), static_cast<double>(ref_stats.max_x), 1.0);
    EXPECT_NEAR(static_cast<double>(mat_stats.min_y), static_cast<double>(ref_stats.min_y), 1.0);
    EXPECT_NEAR(static_cast<double>(mat_stats.max_y), static_cast<double>(ref_stats.max_y), 1.0);

    // 3) L1 update_params() 热更蒙版文字位移 (x: 0.22 -> -0.25, y: -0.18 -> 0.20) 与半透明度 (opacity: 0.5)：
    //    必须零 L2 rebuild 立即生效！
    const std::uint64_t rebuilds_before = mat_ed->rebuild_count();
    ASSERT_TRUE(mat_ed
                    ->update_params(
                        R"json({"clips":{"c_txt":{"x":-0.25,"y":0.20,"opacity":0.5}}})json")
                    .ok());
    EXPECT_EQ(mat_ed->last_change_level(), draft::DraftChangeLevel::l1_params);
    EXPECT_EQ(mat_ed->rebuild_count(), rebuilds_before);

    auto moved_frame = mat_ed->grabber().grab(1500ms);
    ASSERT_TRUE(moved_frame.has_value());
    // 半透明遮罩下红蓝混合（R≈120, B≈120），检测 R 显著高于背景 0 的区域已整体移至左下方。
    const PixelRegionStats moved_stats = measure_matching_pixels(
        moved_frame.value(),
        [](std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t) {
          return r >= 70U && r <= 185U && b >= 70U && g < 40U;
        });
    ASSERT_TRUE(moved_stats.count > 400U);
    EXPECT_TRUE(moved_stats.centroid_x() < 320.0 * 0.35);
    EXPECT_TRUE(moved_stats.centroid_y() > 180.0 * 0.58);
  }

  // 同步验证 CachedRenderPlanBuilder 对 MaskApplyOp 内 matte_layer 的 L1 热刷缓存命中。
  LocalFsOpener opener;
  draft::PathResolver paths(core::path_to_utf8(dir));
  draft::DraftIdRegistry reg;
  auto compiled = draft::load_draft(kMatteDraft, paths, opener, &reg);
  ASSERT_TRUE(compiled.has_value());
  auto spec = std::make_shared<core::SequenceSpec>();
  spec->timeline = std::make_shared<const core::Timeline>(compiled.value().timeline);
  spec->canvas_width = compiled.value().canvas_width;
  spec->canvas_height = compiled.value().canvas_height;
  spec->track_modifiers = compiled.value().track_modifiers;

  core::CachedRenderPlanBuilder cached_builder;
  const core::RenderPlan p1 = cached_builder.build(spec, 1200ms, &compiled.value().effect_params);
  draft::DraftDocument updated_doc = compiled.value().document;
  draft::DraftParams next_p = *updated_doc.params;
  ASSERT_TRUE(
      draft::apply_params_patch(next_p, *updated_doc.topology,
                                R"json({"clips":{"c_txt":{"x":-0.3,"opacity":0.25}}})json")
          .ok());
  updated_doc.params = std::make_shared<draft::DraftParams>(std::move(next_p));
  const core::EffectParams hot_ep = draft::build_effect_params(updated_doc, reg);
  const core::RenderPlan p2 = cached_builder.build(spec, 1600ms, &hot_ep);
  EXPECT_EQ(cached_builder.cache_misses(), std::uint64_t{1});
  EXPECT_EQ(cached_builder.cache_hits(), std::uint64_t{1});

  const core::MaskApplyOp* m1 = nullptr;
  const core::MaskApplyOp* m2 = nullptr;
  for (const core::RenderNode& n : p1.nodes) {
    if (const auto* m = std::get_if<core::MaskApplyOp>(&n.op)) m1 = m;
  }
  for (const core::RenderNode& n : p2.nodes) {
    if (const auto* m = std::get_if<core::MaskApplyOp>(&n.op)) m2 = m;
  }
  ASSERT_TRUE(m1 != nullptr && m2 != nullptr);
  EXPECT_NEAR(m1->matte_layer.transform.translate_x, 0.22 * 320.0, 1e-4);
  EXPECT_NEAR(m2->matte_layer.transform.translate_x, -0.3 * 320.0, 1e-4);
  EXPECT_NEAR(m2->matte_layer.opacity, 0.25, 1e-6);
}

TEST(MaskApply, AdjustmentLayerGradesLowerTracksWithYafxAndLeavesUpperTrackUntouched) {
  const std::filesystem::path prism_pkg = retro_prism_yafx_path();
  ASSERT_TRUE(std::filesystem::is_regular_file(prism_pkg));

  const std::filesystem::path dir = make_mask_test_dir("adjustment_layer_yafx");
  std::filesystem::copy_file(prism_pkg, dir / "retro_prism.yafx",
                             std::filesystem::copy_options::overwrite_existing);
  // 下层双轨：左半白底 + 右半灰白叠加；调节层施加暖红偏色 tint_color=[1.0, 0.2, 0.1, 1.0]；
  // 调节层之上再叠一块左上角纯绿贴纸 (0, 240, 0)，验证上层不受调节层滤镜染色！
  write_solid_bmp(dir / "white.bmp", 160, 120, 230, 230, 230);
  write_solid_bmp(dir / "gray.bmp", 160, 120, 200, 200, 200);
  write_solid_bmp(dir / "green_badge.bmp", 160, 120, 0, 240, 0);

  constexpr std::string_view kAdjDraft = R"json({
    "version": 1,
    "canvas": {"width": 160, "height": 120},
    "assets": {
      "white": "white.bmp",
      "gray": "gray.bmp",
      "badge": "green_badge.bmp",
      "prism": "retro_prism.yafx"
    },
    "tracks": [
      {
        "id": "v_base1",
        "kind": "video",
        "clips": [
          {"id": "c_w", "type": "image", "asset": "white", "timeline": {"start": 0, "end": 3000}}
        ]
      },
      {
        "id": "v_base2",
        "kind": "video",
        "clips": [
          {"id": "c_g", "type": "image", "asset": "gray", "timeline": {"start": 0, "end": 3000}}
        ]
      },
      {
        "id": "v_adj",
        "kind": "video",
        "adjustment": true,
        "effects": [
          {"id": "fx_grade", "asset": "prism"}
        ],
        "clips": [
          {"id": "c_adj", "type": "adjustment", "timeline": {"start": 1000, "end": 3000}}
        ]
      },
      {
        "id": "v_top",
        "kind": "video",
        "clips": [
          {"id": "c_top", "type": "image", "asset": "badge", "timeline": {"start": 0, "end": 3000}}
        ]
      }
    ],
    "params": {
      "clips": {
        "c_g": {"crop_left": 0.5},
        "c_top": {"crop_right": 0.75, "crop_bottom": 0.75}
      },
      "effects": {
        "fx_grade": {
          "args": {
            "strength": 2.0,
            "vignette": 0.8,
            "tint_color": {"type": "rgba", "value": [1.0, 0.05, 0.0, 1.0]}
          }
        }
      }
    }
  })json";

  const draft::ValidationReport report = draft::validate_draft_json(kAdjDraft);
  EXPECT_TRUE(report.ok());

  auto ed = create_test_editor(dir, /*prefer_gpu=*/true);
  ASSERT_TRUE(ed != nullptr);
  ASSERT_TRUE(ed->load(kAdjDraft).ok());
  ASSERT_TRUE(ed->attach_grabber().ok());

  if (!ed->using_gpu_renderer()) {
    return;
  }

  // t = 500ms（调节层片段 [1000, 3000) 尚未生效）：中心像素应保持中性灰白 (R ≈ G ≈ B)。
  auto ungraded = ed->grabber().grab(500ms);
  ASSERT_TRUE(ungraded.has_value());
  const std::uint8_t* ug_center =
      ungraded.value().pixels.data() + std::size_t{60} * ungraded.value().stride +
      std::size_t{80} * 4U;
  EXPECT_NEAR(ug_center[2], ug_center[0], 3);

  // t = 1500ms（调节层生效）：下层左半轨 (x=40) 与右半轨 (x=120) 均被收口合图并染成明显暖红（R 远高于 B），
  // 而位于调节层上方的左上角 (10, 10) 纯绿贴纸完全不受染色与暗角影响！
  auto graded = ed->grabber().grab(1500ms);
  ASSERT_TRUE(graded.has_value());
  const std::uint8_t* gr_left =
      graded.value().pixels.data() + std::size_t{60} * graded.value().stride +
      std::size_t{40} * 4U;
  const std::uint8_t* gr_right =
      graded.value().pixels.data() + std::size_t{60} * graded.value().stride +
      std::size_t{120} * 4U;
  EXPECT_TRUE(static_cast<int>(gr_left[2]) - static_cast<int>(gr_left[0]) > 60);
  EXPECT_TRUE(static_cast<int>(gr_right[2]) - static_cast<int>(gr_right[0]) > 55);

  const std::uint8_t* top_badge =
      graded.value().pixels.data() + std::size_t{10} * graded.value().stride +
      std::size_t{10} * 4U;
  EXPECT_TRUE(top_badge[0] < 15U);
  EXPECT_TRUE(top_badge[1] > 225U);
  EXPECT_TRUE(top_badge[2] < 15U);

  // L1 update_params() 热切换调节层特效 bypass=true：零 L2 rebuild 立即恢复中性色。
  const std::uint64_t rebuilds_before = ed->rebuild_count();
  ASSERT_TRUE(ed->update_params(R"json({"effects":{"fx_grade":{"bypass":true}}})json").ok());
  EXPECT_EQ(ed->rebuild_count(), rebuilds_before);
  auto bypassed = ed->grabber().grab(1500ms);
  ASSERT_TRUE(bypassed.has_value());
  const std::uint8_t* bp_right =
      bypassed.value().pixels.data() + std::size_t{60} * bypassed.value().stride +
      std::size_t{120} * 4U;
  EXPECT_NEAR(bp_right[2], bp_right[0], 3);
}

TEST(MaskApply, ValidatorRejectsMissingMatteAudioMatteAndDependencyCyclesAndRoundtripsCodec) {
  // 1) 拦截不存在的蒙版轨
  constexpr std::string_view kMissingMatte = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "a.mp4"},
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "matte": {"track": "v_ghost", "mode": "alpha"},
        "clips": [{"id": "c1", "type": "video", "asset": "a1", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}}]
      }
    ]
  })json";
  const auto rep_missing = draft::validate_draft_json(kMissingMatte);
  EXPECT_FALSE(rep_missing.ok());
  EXPECT_TRUE(has_issue(rep_missing, draft::ValidationSeverity::error, "DANGLING_MATTE_TRACK",
                        "/tracks/0/matte/track"));

  // 2) 拦截引用音频轨作为蒙版源
  constexpr std::string_view kAudioMatte = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "a.mp4", "s1": "s.m4a"},
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "matte": {"track": "aud1", "mode": "luma"},
        "clips": [{"id": "c1", "type": "video", "asset": "a1", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}}]
      },
      {
        "id": "aud1",
        "kind": "audio",
        "clips": [{"id": "ca1", "type": "audio", "asset": "s1", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}}]
      }
    ]
  })json";
  const auto rep_audio = draft::validate_draft_json(kAudioMatte);
  EXPECT_FALSE(rep_audio.ok());
  EXPECT_TRUE(has_issue(rep_audio, draft::ValidationSeverity::error, "INVALID_MATTE_TRACK_KIND",
                        "/tracks/0/matte/track"));

  // 3) 拦截 A -> B -> A 有向图循环依赖与自遮罩 A -> A
  constexpr std::string_view kCycleAB = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "a.mp4"},
    "tracks": [
      {
        "id": "vA",
        "kind": "video",
        "matte": {"track": "vB", "mode": "alpha"},
        "clips": [{"id": "c1", "type": "video", "asset": "a1", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}}]
      },
      {
        "id": "vB",
        "kind": "video",
        "matte": {"track": "vA", "mode": "inv_luma"},
        "clips": [{"id": "c2", "type": "video", "asset": "a1", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}}]
      }
    ]
  })json";
  const auto rep_cycle = draft::validate_draft_json(kCycleAB);
  EXPECT_FALSE(rep_cycle.ok());
  EXPECT_TRUE(has_issue(rep_cycle, draft::ValidationSeverity::error, "MATTE_DEPENDENCY_CYCLE"));

  constexpr std::string_view kSelfCycle = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"a1": "a.mp4"},
    "tracks": [
      {
        "id": "v_self",
        "kind": "video",
        "matte": {"track": "v_self"},
        "clips": [{"id": "c1", "type": "video", "asset": "a1", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}}]
      }
    ]
  })json";
  const auto rep_self = draft::validate_draft_json(kSelfCycle);
  EXPECT_FALSE(rep_self.ok());
  EXPECT_TRUE(has_issue(rep_self, draft::ValidationSeverity::error, "MATTE_DEPENDENCY_CYCLE",
                        "/tracks/0/matte/track"));

  // 4) 拦截音频轨上非法声明 guide / adjustment
  constexpr std::string_view kAudioGuide = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"s1": "s.m4a"},
    "tracks": [
      {
        "id": "a1",
        "kind": "audio",
        "guide": true,
        "adjustment": true,
        "clips": []
      }
    ]
  })json";
  const auto rep_audio_flags = draft::validate_draft_json(kAudioGuide);
  EXPECT_FALSE(rep_audio_flags.ok());
  EXPECT_TRUE(
      has_issue(rep_audio_flags, draft::ValidationSeverity::error, "INVALID_GUIDE_TRACK"));
  EXPECT_TRUE(
      has_issue(rep_audio_flags, draft::ValidationSeverity::error, "INVALID_ADJUSTMENT_TRACK"));

  // 5) parse_draft <-> serialize_draft 无损往返校验
  constexpr std::string_view kValidFull = R"json({
    "version": 1,
    "canvas": {"width": 1920, "height": 1080},
    "assets": {"v1": "a.mp4", "fx": "grade.yafx"},
    "tracks": [
      {
        "id": "main",
        "kind": "video",
        "matte": {"track": "matte_src", "mode": "inv_luma", "port": 1},
        "clips": [{"id": "c1", "type": "video", "asset": "v1", "timeline": {"start": 0, "end": 2000}, "source": {"in": 0}}]
      },
      {
        "id": "matte_src",
        "kind": "video",
        "guide": true,
        "clips": [{"id": "cm", "type": "image", "asset": "v1", "timeline": {"start": 0, "end": 2000}}]
      },
      {
        "id": "adj",
        "kind": "video",
        "adjustment": true,
        "effects": [{"id": "fx1", "asset": "fx"}],
        "clips": [{"id": "ca", "type": "adjustment", "timeline": {"start": 500, "end": 1500}}]
      }
    ],
    "params": {
      "effects": {
        "fx1": {"bypass": false, "args": {"strength": 0.75}}
      }
    }
  })json";
  ASSERT_TRUE(draft::validate_draft_json(kValidFull).ok());
  auto parsed1 = draft::parse_draft(kValidFull);
  ASSERT_TRUE(parsed1.has_value());
  EXPECT_TRUE(parsed1.value().warnings.empty());
  const std::string dumped = draft::serialize_draft(parsed1.value().document);
  ASSERT_TRUE(draft::validate_draft_json(dumped).ok());
  auto parsed2 = draft::parse_draft(dumped);
  ASSERT_TRUE(parsed2.has_value());
  EXPECT_TRUE(parsed1.value().document == parsed2.value().document);
}
