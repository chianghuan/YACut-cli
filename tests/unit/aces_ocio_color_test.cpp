// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/config.hpp"
#include "yacut/core/color_management.hpp"
#include "yacut/core/color_math.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/cube_lut.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/hal/surface.hpp"

#if YACUT_HAS_VULKAN
#include "yacut/platform/vulkan/vulkan_renderer.hpp"
#endif
#if defined(__APPLE__)
#include "yacut/platform/apple/metal_renderer.hpp"
#endif

namespace {

struct TempColorDir {
  std::filesystem::path path;
  explicit TempColorDir(std::string_view tag) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path = std::filesystem::temp_directory_path() /
           ("yacut_aces_" + std::string(tag) + "_" + std::to_string(stamp));
    std::filesystem::create_directories(path);
  }
  ~TempColorDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

std::filesystem::path write_text(const std::filesystem::path& file, std::string_view text) {
  std::ofstream out(file, std::ios::binary | std::ios::trunc);
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
  return file;
}

class LocalAssetOpener final : public yacut::draft::AssetOpener {
 public:
  yacut::core::Status open(std::string_view, std::string_view path) override {
    std::error_code ec;
    const std::u8string u8(path.begin(), path.end());
    if (!std::filesystem::is_regular_file(std::filesystem::path(u8), ec) || ec) {
      return yacut::core::ErrorCode::container_open_failed;
    }
    return {};
  }
};

}  // namespace

TEST(AcesOcioColor, BradfordCatPreservesNeutralWhiteAcrossD65AndD60) {
  using namespace yacut::core::color_math;
  const Mat3 to_ap1 = gamut_matrix(yacut::hal::ColorPrimaries::bt709,
                                   yacut::hal::ColorPrimaries::aces_ap1);
  const Mat3 from_ap1 = gamut_matrix(yacut::hal::ColorPrimaries::aces_ap1,
                                     yacut::hal::ColorPrimaries::bt709);

  // D65 白点 (1,1,1) 经 Bradford CAT 映射至 ACEScg (D60) 必须仍为严格中性白 (1,1,1)。
  for (int r = 0; r < 3; ++r) {
    const float row_sum = to_ap1.m[r][0] + to_ap1.m[r][1] + to_ap1.m[r][2];
    EXPECT_TRUE(std::abs(row_sum - 1.0F) < 1e-4F);
  }
  // 标准 Rec.709/sRGB -> ACEScg (Bradford) 首行系数参考值：(0.6131, 0.3395, 0.0474)。
  EXPECT_TRUE(std::abs(to_ap1.m[0][0] - 0.6131F) < 2e-3F);
  EXPECT_TRUE(std::abs(to_ap1.m[0][1] - 0.3395F) < 2e-3F);
  EXPECT_TRUE(std::abs(to_ap1.m[0][2] - 0.0474F) < 2e-3F);

  // 正逆矩阵乘积必须为单位阵。
  for (int r = 0; r < 3; ++r) {
    for (int c = 0; c < 3; ++c) {
      const float v = from_ap1.m[r][0] * to_ap1.m[0][c] +
                      from_ap1.m[r][1] * to_ap1.m[1][c] +
                      from_ap1.m[r][2] * to_ap1.m[2][c];
      const float expected = (r == c) ? 1.0F : 0.0F;
      EXPECT_TRUE(std::abs(v - expected) < 1e-4F);
    }
  }
}

TEST(AcesOcioColor, AcesCctShaperRoundTripsNegativeToeAndHdrRange) {
  using namespace yacut::core::color_math;
  const std::array<float, 8> samples{-0.005F, 0.0F, 0.004F, 0.0078125F, 0.18F, 1.0F, 16.0F, 100.0F};
  for (float x : samples) {
    const float encoded = acescct_encode(x);
    EXPECT_TRUE(encoded >= 0.0F && encoded <= 1.0F);
    const float decoded = acescct_decode(encoded);
    const float tol = std::max(1e-5F, std::abs(x) * 1e-5F);
    EXPECT_TRUE(std::abs(decoded - x) < tol);
  }
}

TEST(AcesOcioColor, CubeLutParsesAndEvaluatesTrilinearly) {
  // 2x2x2 .cube：通道循环映射 (r, g, b) -> (g, b, r)
  constexpr std::string_view kCube = R"(
# synthetic swap LUT
TITLE "ChannelCycle"
LUT_3D_SIZE 2
DOMAIN_MIN 0.0 0.0 0.0
DOMAIN_MAX 1.0 1.0 1.0
0.0 0.0 0.0
0.0 0.0 1.0
1.0 0.0 0.0
1.0 0.0 1.0
0.0 1.0 0.0
0.0 1.0 1.0
1.0 1.0 0.0
1.0 1.0 1.0
)";
  auto parsed = yacut::core::parse_cube_lut_text(kCube);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed.value().edge_size, 2U);
  EXPECT_EQ(parsed.value().description, "ChannelCycle");
  EXPECT_TRUE(parsed.value().hash != 0ULL);

  const auto out = parsed.value().evaluate(0.25F, 0.50F, 0.75F);
  EXPECT_TRUE(std::abs(out[0] - 0.50F) < 1e-5F);
  EXPECT_TRUE(std::abs(out[1] - 0.75F) < 1e-5F);
  EXPECT_TRUE(std::abs(out[2] - 0.25F) < 1e-5F);
}

#if YACUT_HAS_OCIO
TEST(AcesOcioColor, OcioV2BuiltinAces2AndBakedLutMatchCpuProcessor) {
  ASSERT_TRUE(yacut::core::ocio_backend_available());

  yacut::core::ColorManagementConfig cfg;
  cfg.enabled = true;
  cfg.lut_edge_size = 65U;
  auto created = yacut::core::create_color_management_backend(cfg);
  ASSERT_TRUE(created.has_value());
  const auto& backend = *created.value();
  EXPECT_TRUE(backend.is_ocio());
  EXPECT_EQ(backend.backend_name(), "opencolorio-v2");
  EXPECT_TRUE(backend.active_config_name().find("aces-v2") != std::string_view::npos);
  EXPECT_FALSE(backend.color_spaces().empty());
  EXPECT_FALSE(backend.displays().empty());

  const yacut::hal::ColorInfo srgb_src{yacut::hal::ColorPrimaries::bt709,
                                       yacut::hal::TransferFunction::srgb,
                                       yacut::hal::MatrixCoefficients::identity,
                                       yacut::hal::ColorRange::full,
                                       yacut::hal::BitDepth::bit8};
  const yacut::hal::ColorInfo rec709_dst{yacut::hal::ColorPrimaries::bt709,
                                         yacut::hal::TransferFunction::sdr,
                                         yacut::hal::MatrixCoefficients::bt709,
                                         yacut::hal::ColorRange::limited,
                                         yacut::hal::BitDepth::bit8};

  // 1. IDT (sRGB -> ACEScg): 烘焙 65³ 3D LUT 与 OCIO CPUProcessor 直算严格对账。
  auto idt_lut = backend.bake_input_lut(srgb_src, yacut::hal::ColorPrimaries::aces_ap1);
  ASSERT_TRUE(idt_lut != nullptr);
  ASSERT_TRUE(idt_lut->valid());
  EXPECT_EQ(idt_lut->edge_size, 65U);

  std::vector<float> idt_samples = {
      0.18F, 0.18F, 0.18F,
      0.50F, 0.50F, 0.50F,
      0.85F, 0.25F, 0.15F,
      0.15F, 0.75F, 0.40F,
  };
  std::vector<float> idt_cpu = idt_samples;
  ASSERT_TRUE(backend.apply_input_cpu(idt_cpu, srgb_src, yacut::hal::ColorPrimaries::aces_ap1).ok());
  for (std::size_t i = 0; i < idt_samples.size(); i += 3U) {
    const auto lut_val = idt_lut->evaluate(idt_samples[i], idt_samples[i + 1U], idt_samples[i + 2U]);
    for (int ch = 0; ch < 3; ++ch) {
      EXPECT_TRUE(std::abs(lut_val[static_cast<std::size_t>(ch)] - idt_cpu[i + ch]) < 0.015F);
    }
  }

  // 2. ODT (ACEScg -> Rec.709 SDR via ACES 2.0 Output Transform): ACEScct Shaper + 65³ LUT 精度对账。
  auto odt_lut = backend.bake_output_lut(yacut::hal::ColorPrimaries::aces_ap1, rec709_dst);
  ASSERT_TRUE(odt_lut != nullptr);
  ASSERT_TRUE(odt_lut->valid());
  EXPECT_EQ(odt_lut->shaper, yacut::core::ColorShaperMode::acescct);

  std::vector<float> odt_samples = {
      0.02F, 0.02F, 0.02F,
      0.18F, 0.18F, 0.18F,
      1.00F, 0.50F, 0.20F,
      8.00F, 6.00F, 4.00F,  // +5.5 档高光，验证 ACEScct Shaper 对 HDR 高光的平滑滚降
  };
  std::vector<float> odt_cpu = odt_samples;
  ASSERT_TRUE(backend.apply_output_cpu(odt_cpu, yacut::hal::ColorPrimaries::aces_ap1, rec709_dst).ok());
  for (std::size_t i = 0; i < odt_samples.size(); i += 3U) {
    const auto lut_val = odt_lut->evaluate(odt_samples[i], odt_samples[i + 1U], odt_samples[i + 2U]);
    for (int ch = 0; ch < 3; ++ch) {
      EXPECT_TRUE(std::abs(lut_val[static_cast<std::size_t>(ch)] - odt_cpu[i + ch]) < 0.015F);
    }
  }
}

TEST(AcesOcioColor, OcioV2LoadsExternalOcioConfigFile) {
  TempColorDir dir("ext_ocio");
  const auto ocio_path = write_text(
      dir.path / "custom.ocio",
      R"yaml(ocio_profile_version: 2

environment: {}
search_path: ""
strictparsing: true
luma: [0.2126, 0.7152, 0.0722]

roles:
  default: ACEScg
  scene_linear: ACEScg

file_rules:
  - !<Rule> {name: Default, colorspace: ACEScg}

displays:
  Rec.1886 Rec.709 - Display:
    - !<View> {name: CustomHalfGain, colorspace: HalfGainOut}

active_displays: [Rec.1886 Rec.709 - Display]
active_views: [CustomHalfGain]

colorspaces:
  - !<ColorSpace>
    name: ACEScg
    family: ACES
    isdata: false
    allocation: lg2
    allocationvars: [-8, 5, 0.00390625]

  - !<ColorSpace>
    name: sRGB - Texture
    family: Utility
    isdata: false
    to_scene_reference: !<MatrixTransform> {matrix: [0.5, 0, 0, 0,  0, 0.5, 0, 0,  0, 0, 0.5, 0,  0, 0, 0, 1]}

  - !<ColorSpace>
    name: HalfGainOut
    family: Output
    isdata: false
    from_scene_reference: !<MatrixTransform> {matrix: [0.5, 0, 0, 0,  0, 0.5, 0, 0,  0, 0, 0.5, 0,  0, 0, 0, 1]}
)yaml");

  yacut::core::ColorManagementConfig cfg;
  cfg.enabled = true;
  cfg.ocio_config_path = ocio_path.string();
  cfg.lut_edge_size = 33U;
  auto created = yacut::core::create_color_management_backend(cfg);
  ASSERT_TRUE(created.has_value());
  EXPECT_TRUE(created.value()->is_ocio());

  const yacut::hal::ColorInfo srgb_src{yacut::hal::ColorPrimaries::bt709,
                                       yacut::hal::TransferFunction::srgb};
  std::vector<float> px = {0.8F, 0.4F, 0.2F};
  ASSERT_TRUE(
      created.value()->apply_input_cpu(px, srgb_src, yacut::hal::ColorPrimaries::aces_ap1).ok());
  EXPECT_TRUE(std::abs(px[0] - 0.4F) < 1e-4F);
  EXPECT_TRUE(std::abs(px[1] - 0.2F) < 1e-4F);
  EXPECT_TRUE(std::abs(px[2] - 0.1F) < 1e-4F);

  // 非法外部路径必须显式报错，绝不静默吞错。
  cfg.ocio_config_path = (dir.path / "does_not_exist.ocio").string();
  auto bad = yacut::core::create_color_management_backend(cfg);
  EXPECT_FALSE(bad.has_value());
}
#endif

TEST(AcesOcioColor, EditorAcesCgWorkingSpaceEndToEnd) {
  TempColorDir dir("editor_aces");
  write_text(
      dir.path / "patch.svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
  <rect width="64" height="64" fill="#CC8844"/>
</svg>)svg");

  yacut::editor::EditorConfig cfg;
  cfg.resource_root = dir.path.string();
  cfg.asset_opener = std::make_shared<LocalAssetOpener>();
  cfg.working_color_space = yacut::editor::WorkingColorSpace::aces_cg;
  cfg.prefer_gpu = false;
  auto ed_res = yacut::editor::YACutEditor::create(std::move(cfg));
  ASSERT_TRUE(ed_res.has_value());
  auto& ed = *ed_res.value();
  ASSERT_TRUE(ed.color_management() != nullptr);
#if YACUT_HAS_OCIO
  EXPECT_TRUE(ed.color_management()->is_ocio());
#endif

  const std::string draft = R"json({
    "version": 1,
    "canvas": {"width": 64, "height": 64},
    "assets": {"img1": "patch.svg"},
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {
            "id": "c1",
            "type": "image",
            "asset": "img1",
            "layer": 0,
            "timeline": {"start": 0, "end": 500}
          }
        ]
      }
    ]
  })json";
  ASSERT_TRUE(ed.load(draft).ok());
  ASSERT_TRUE(ed.attach_grabber().ok());
  auto grabbed = ed.grabber().grab(std::chrono::milliseconds(0));
  ASSERT_TRUE(grabbed.has_value());
  EXPECT_EQ(grabbed.value().width, 64U);
  EXPECT_EQ(grabbed.value().height, 64U);
  // 中心像素在经过 ACES 2.0 ODT 后应仍保持暖橙色 (R > G > B) 且非黑。
  const std::uint8_t* p = grabbed.value().pixels.data() + (32U * 64U + 32U) * 4U;
  EXPECT_TRUE(p[2] > p[1] && p[1] > p[0]);
  EXPECT_TRUE(p[2] > 80U);
}

#if YACUT_HAS_VULKAN && YACUT_HAS_OCIO
TEST(AcesOcioColor, VulkanGpuColorConvert3dLutIdtAndReadbackOdtRoundTrip) {
  yacut::platform::vulkan::VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  yacut::core::ColorManagementConfig cm_cfg;
  cm_cfg.enabled = true;
  cm_cfg.lut_edge_size = 65U;
  auto cm_res = yacut::core::create_color_management_backend(cm_cfg);
  ASSERT_TRUE(cm_res.has_value());
  const auto& cm = *cm_res.value();

  const yacut::hal::ColorInfo srgb_src{yacut::hal::ColorPrimaries::bt709,
                                       yacut::hal::TransferFunction::srgb,
                                       yacut::hal::MatrixCoefficients::identity,
                                       yacut::hal::ColorRange::full,
                                       yacut::hal::BitDepth::bit8,
                                       yacut::hal::AlphaMode::straight};
  const yacut::hal::ColorInfo acescg_work{yacut::hal::ColorPrimaries::aces_ap1,
                                          yacut::hal::TransferFunction::linear,
                                          yacut::hal::MatrixCoefficients::identity,
                                          yacut::hal::ColorRange::full,
                                          yacut::hal::BitDepth::float16,
                                          yacut::hal::AlphaMode::premultiplied};
  const yacut::hal::ColorInfo srgb_dst{yacut::hal::ColorPrimaries::bt709,
                                       yacut::hal::TransferFunction::srgb,
                                       yacut::hal::MatrixCoefficients::identity,
                                       yacut::hal::ColorRange::full,
                                       yacut::hal::BitDepth::bit8,
                                       yacut::hal::AlphaMode::straight};

  auto idt_lut = cm.bake_input_lut(srgb_src, yacut::hal::ColorPrimaries::aces_ap1);
  auto odt_lut = cm.bake_output_lut(yacut::hal::ColorPrimaries::aces_ap1, srgb_dst);
  ASSERT_TRUE(idt_lut != nullptr && idt_lut->valid());
  ASSERT_TRUE(odt_lut != nullptr && odt_lut->valid());

  // 构造 4x4 暖橙色半透明直通 BGRA8 贴图 (B=60, G=140, R=210, A=128)
  std::vector<std::uint8_t> src_bgra(4U * 4U * 4U);
  for (std::size_t i = 0; i < 16U; ++i) {
    src_bgra[i * 4U + 0U] = 60U;
    src_bgra[i * 4U + 1U] = 140U;
    src_bgra[i * 4U + 2U] = 210U;
    src_bgra[i * 4U + 3U] = 128U;
  }

  yacut::hal::ExternalTexture ext;
  ext.native_handle = src_bgra.data();
  ext.kind = yacut::hal::TextureKind::cpu_buffer;
  ext.format = yacut::hal::PixelFormat::bgra8;
  ext.width = 4U;
  ext.height = 4U;
  ext.color = srgb_src;
  auto imported = renderer.context().import_texture(ext);
  ASSERT_TRUE(imported.has_value());

  // 1) GPU 硬件 3D 纹理采样执行 ACES 2.0 IDT -> RGBA16F Linear Premultiplied ACEScg
  yacut::hal::ColorConvertRequest cc_req;
  cc_req.input = imported.value().frame;
  cc_req.output_width = 4U;
  cc_req.output_height = 4U;
  cc_req.output_format = yacut::hal::PixelFormat::rgba16f;
  cc_req.output_color = acescg_work;
  cc_req.preserve_hdr_linear = true;
  cc_req.color_lut = idt_lut;
  auto converted = yacut::core::sync_wait(
      renderer.color_convert_renderer()->render(cc_req, yacut::core::VideoToken{}));
  ASSERT_TRUE(converted.has_value());
  ASSERT_TRUE(converted.value().frame.valid());

  // 2) 回读时自动线性反解预乘 Alpha + 执行 ACES 2.0 ODT 3D LUT -> Straight BGRA8
  std::vector<std::uint8_t> out_bgra(4U * 4U * 4U, 0U);
  yacut::hal::ReadbackTarget rb;
  rb.data = out_bgra.data();
  rb.width = 4U;
  rb.height = 4U;
  rb.format = yacut::hal::PixelFormat::bgra8;
  rb.output_color = srgb_dst;
  rb.color_lut = odt_lut;
  rb.unpremultiply_alpha = true;
  ASSERT_TRUE(renderer.context().readback(converted.value().frame, rb).ok());

  // 对比 CPU 端完整 OCIO IDT -> ODT 参考结果：验证 GPU 硬件 3D LUT 与反预乘双正确！
  std::vector<float> ref = {210.0F / 255.0F, 140.0F / 255.0F, 60.0F / 255.0F};
  ASSERT_TRUE(cm.apply_input_cpu(ref, srgb_src, yacut::hal::ColorPrimaries::aces_ap1).ok());
  ASSERT_TRUE(cm.apply_output_cpu(ref, yacut::hal::ColorPrimaries::aces_ap1, srgb_dst).ok());
  const int ref_r = static_cast<int>(std::lround(std::clamp(ref[0], 0.0F, 1.0F) * 255.0F));
  const int ref_g = static_cast<int>(std::lround(std::clamp(ref[1], 0.0F, 1.0F) * 255.0F));
  const int ref_b = static_cast<int>(std::lround(std::clamp(ref[2], 0.0F, 1.0F) * 255.0F));

  EXPECT_TRUE(std::abs(static_cast<int>(out_bgra[2]) - ref_r) <= 4);
  EXPECT_TRUE(std::abs(static_cast<int>(out_bgra[1]) - ref_g) <= 4);
  EXPECT_TRUE(std::abs(static_cast<int>(out_bgra[0]) - ref_b) <= 4);
  EXPECT_TRUE(std::abs(static_cast<int>(out_bgra[3]) - 128) <= 2);
}
#endif

TEST(AcesOcioColor, GamutMatrixIsConstexprAndMatchesBradford) {
  constexpr auto m_bt2020_709 = yacut::core::color_math::gamut_matrix(
      yacut::hal::ColorPrimaries::bt2020, yacut::hal::ColorPrimaries::bt709);
  constexpr auto m_aces_709 = yacut::core::color_math::gamut_matrix(
      yacut::hal::ColorPrimaries::aces_ap1, yacut::hal::ColorPrimaries::bt709);
  static_assert(m_bt2020_709.m[0][0] > 1.5F && m_bt2020_709.m[1][1] > 1.0F);
  // 白点 D60 (1,1,1) 经 Bradford CAT 映射到 D65 BT.709 后应保持中性灰 (1,1,1)。
  const float r = m_aces_709.m[0][0] + m_aces_709.m[0][1] + m_aces_709.m[0][2];
  const float g = m_aces_709.m[1][0] + m_aces_709.m[1][1] + m_aces_709.m[1][2];
  const float b = m_aces_709.m[2][0] + m_aces_709.m[2][1] + m_aces_709.m[2][2];
  EXPECT_TRUE(std::abs(r - 1.0F) < 1e-3F);
  EXPECT_TRUE(std::abs(g - 1.0F) < 1e-3F);
  EXPECT_TRUE(std::abs(b - 1.0F) < 1e-3F);
}

#if defined(__APPLE__)
TEST(AcesOcioColor, MetalGpuReadback3dLutAndUnpremultiplyMatchesCpu) {
  yacut::platform::apple::MetalRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  // 构造 17^3 ACEScct Shaper 3D LUT：输出对输入 log 坐标做非对称通道映射（R' = 0.8*u, G' = 0.6*v + 0.1, B' = 0.5*w + 0.2）。
  auto lut = std::make_shared<yacut::core::BakedColorLut3D>();
  lut->edge_size = 17U;
  lut->shaper = yacut::core::ColorShaperMode::acescct;
  lut->rgba.resize(17U * 17U * 17U * 4U);
  const float inv = 1.0F / 16.0F;
  for (std::uint32_t b = 0; b < 17U; ++b) {
    for (std::uint32_t g = 0; g < 17U; ++g) {
      for (std::uint32_t r = 0; r < 17U; ++r) {
        const std::size_t idx = (static_cast<std::size_t>(b) * 17U + g) * 17U + r;
        const float u = static_cast<float>(r) * inv;
        const float v = static_cast<float>(g) * inv;
        const float w = static_cast<float>(b) * inv;
        lut->rgba[idx * 4U + 0U] = 0.8F * u;
        lut->rgba[idx * 4U + 1U] = 0.6F * v + 0.1F;
        lut->rgba[idx * 4U + 2U] = 0.5F * w + 0.2F;
        lut->rgba[idx * 4U + 3U] = 1.0F;
      }
    }
  }
  lut->compute_hash();

  const yacut::hal::ColorInfo srgb_src{yacut::hal::ColorPrimaries::bt709,
                                       yacut::hal::TransferFunction::srgb,
                                       yacut::hal::MatrixCoefficients::identity,
                                       yacut::hal::ColorRange::full,
                                       yacut::hal::BitDepth::bit8,
                                       yacut::hal::AlphaMode::straight};
  const yacut::hal::ColorInfo lin_work{yacut::hal::ColorPrimaries::bt709,
                                       yacut::hal::TransferFunction::linear,
                                       yacut::hal::MatrixCoefficients::identity,
                                       yacut::hal::ColorRange::full,
                                       yacut::hal::BitDepth::float16,
                                       yacut::hal::AlphaMode::premultiplied};
  const yacut::hal::ColorInfo srgb_dst{yacut::hal::ColorPrimaries::bt709,
                                       yacut::hal::TransferFunction::srgb,
                                       yacut::hal::MatrixCoefficients::identity,
                                       yacut::hal::ColorRange::full,
                                       yacut::hal::BitDepth::bit8,
                                       yacut::hal::AlphaMode::straight};

  // 4x4 半透明直通 BGRA8 (B=64, G=144, R=216, A=128)
  std::vector<std::uint8_t> src_bgra(4U * 4U * 4U);
  for (std::size_t i = 0; i < 16U; ++i) {
    src_bgra[i * 4U + 0U] = 64U;
    src_bgra[i * 4U + 1U] = 144U;
    src_bgra[i * 4U + 2U] = 216U;
    src_bgra[i * 4U + 3U] = 128U;
  }

  yacut::hal::ExternalTexture ext;
  ext.native_handle = src_bgra.data();
  ext.kind = yacut::hal::TextureKind::cpu_buffer;
  ext.format = yacut::hal::PixelFormat::bgra8;
  ext.width = 4U;
  ext.height = 4U;
  ext.color = srgb_src;
  auto imported = renderer.context().import_texture(ext);
  ASSERT_TRUE(imported.has_value());

  yacut::hal::ColorConvertRequest cc_req;
  cc_req.input = imported.value().frame;
  cc_req.output_width = 4U;
  cc_req.output_height = 4U;
  cc_req.output_format = yacut::hal::PixelFormat::rgba16f;
  cc_req.output_color = lin_work;
  auto converted = yacut::core::sync_wait(
      renderer.color_convert_renderer()->render(cc_req, yacut::core::VideoToken{}));
  ASSERT_TRUE(converted.has_value());
  ASSERT_TRUE(converted.value().frame.valid());

  std::vector<std::uint8_t> out_bgra(4U * 4U * 4U, 0U);
  yacut::hal::ReadbackTarget rb;
  rb.data = out_bgra.data();
  rb.width = 4U;
  rb.height = 4U;
  rb.format = yacut::hal::PixelFormat::bgra8;
  rb.output_color = srgb_dst;
  rb.color_lut = lut;
  rb.unpremultiply_alpha = true;
  ASSERT_TRUE(renderer.context().readback(converted.value().frame, rb).ok());

  const float lin_r = yacut::core::color_math::to_linear(216.0F / 255.0F,
                                                         yacut::core::color_math::kTransferSrgb);
  const float lin_g = yacut::core::color_math::to_linear(144.0F / 255.0F,
                                                         yacut::core::color_math::kTransferSrgb);
  const float lin_b = yacut::core::color_math::to_linear(64.0F / 255.0F,
                                                         yacut::core::color_math::kTransferSrgb);
  const auto ref = lut->evaluate(lin_r, lin_g, lin_b);
  const int ref_r = static_cast<int>(std::lround(std::clamp(ref[0], 0.0F, 1.0F) * 255.0F));
  const int ref_g = static_cast<int>(std::lround(std::clamp(ref[1], 0.0F, 1.0F) * 255.0F));
  const int ref_b = static_cast<int>(std::lround(std::clamp(ref[2], 0.0F, 1.0F) * 255.0F));

  EXPECT_TRUE(std::abs(static_cast<int>(out_bgra[2]) - ref_r) <= 3);
  EXPECT_TRUE(std::abs(static_cast<int>(out_bgra[1]) - ref_g) <= 3);
  EXPECT_TRUE(std::abs(static_cast<int>(out_bgra[0]) - ref_b) <= 3);
  EXPECT_TRUE(std::abs(static_cast<int>(out_bgra[3]) - 128) <= 2);
}
#endif

#if YACUT_HAS_VULKAN
TEST(AcesOcioColor, VulkanGpuComputeReadback3dLutNv12AndP010MatchesCpu) {
  yacut::platform::vulkan::VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  auto lut = std::make_shared<yacut::core::BakedColorLut3D>();
  lut->edge_size = 17U;
  lut->shaper = yacut::core::ColorShaperMode::acescct;
  lut->rgba.resize(17U * 17U * 17U * 4U);
  const float inv = 1.0F / 16.0F;
  for (std::uint32_t b = 0; b < 17U; ++b) {
    for (std::uint32_t g = 0; g < 17U; ++g) {
      for (std::uint32_t r = 0; r < 17U; ++r) {
        const std::size_t idx = (static_cast<std::size_t>(b) * 17U + g) * 17U + r;
        lut->rgba[idx * 4U + 0U] = 0.8F * static_cast<float>(r) * inv;
        lut->rgba[idx * 4U + 1U] = 0.6F * static_cast<float>(g) * inv + 0.1F;
        lut->rgba[idx * 4U + 2U] = 0.5F * static_cast<float>(b) * inv + 0.2F;
        lut->rgba[idx * 4U + 3U] = 1.0F;
      }
    }
  }
  lut->compute_hash();

  // 故意选用 6x4（宽度非 4 的倍数），覆盖 NV12 4x2 块与 P010 2x2 块的行对齐与边界裁剪。
  constexpr std::uint32_t kW = 6U;
  constexpr std::uint32_t kH = 4U;
  const yacut::hal::ColorInfo srgb_src{yacut::hal::ColorPrimaries::bt709,
                                       yacut::hal::TransferFunction::srgb,
                                       yacut::hal::MatrixCoefficients::identity,
                                       yacut::hal::ColorRange::full,
                                       yacut::hal::BitDepth::bit8,
                                       yacut::hal::AlphaMode::straight};
  const yacut::hal::ColorInfo lin_work{yacut::hal::ColorPrimaries::bt709,
                                       yacut::hal::TransferFunction::linear,
                                       yacut::hal::MatrixCoefficients::identity,
                                       yacut::hal::ColorRange::full,
                                       yacut::hal::BitDepth::float16,
                                       yacut::hal::AlphaMode::premultiplied};

  std::vector<std::uint8_t> src_bgra(kW * kH * 4U);
  for (std::size_t i = 0; i < kW * kH; ++i) {
    src_bgra[i * 4U + 0U] = 64U;
    src_bgra[i * 4U + 1U] = 144U;
    src_bgra[i * 4U + 2U] = 216U;
    src_bgra[i * 4U + 3U] = 255U;
  }

  yacut::hal::ExternalTexture ext;
  ext.native_handle = src_bgra.data();
  ext.kind = yacut::hal::TextureKind::cpu_buffer;
  ext.format = yacut::hal::PixelFormat::bgra8;
  ext.width = kW;
  ext.height = kH;
  ext.color = srgb_src;
  auto imported = renderer.context().import_texture(ext);
  ASSERT_TRUE(imported.has_value());

  yacut::hal::ColorConvertRequest cc_req;
  cc_req.input = imported.value().frame;
  cc_req.output_width = kW;
  cc_req.output_height = kH;
  cc_req.output_format = yacut::hal::PixelFormat::rgba16f;
  cc_req.output_color = lin_work;
  auto converted = yacut::core::sync_wait(
      renderer.color_convert_renderer()->render(cc_req, yacut::core::VideoToken{}));
  ASSERT_TRUE(converted.has_value());

  const float lin_r = yacut::core::color_math::to_linear(216.0F / 255.0F,
                                                         yacut::core::color_math::kTransferSrgb);
  const float lin_g = yacut::core::color_math::to_linear(144.0F / 255.0F,
                                                         yacut::core::color_math::kTransferSrgb);
  const float lin_b = yacut::core::color_math::to_linear(64.0F / 255.0F,
                                                         yacut::core::color_math::kTransferSrgb);
  const auto ref_rgb = lut->evaluate(lin_r, lin_g, lin_b);

  // 1) NV12 GPU Compute 回读验证
  const yacut::hal::ColorInfo nv12_dst{yacut::hal::ColorPrimaries::bt709,
                                       yacut::hal::TransferFunction::sdr,
                                       yacut::hal::MatrixCoefficients::bt709,
                                       yacut::hal::ColorRange::limited,
                                       yacut::hal::BitDepth::bit8,
                                       yacut::hal::AlphaMode::straight};
  std::vector<std::uint8_t> nv12_y(kW * kH, 0U);
  std::vector<std::uint8_t> nv12_uv((kW / 2U) * (kH / 2U) * 2U, 0U);
  yacut::hal::ReadbackTarget rb_nv12;
  rb_nv12.data = nv12_y.data();
  rb_nv12.uv_data = nv12_uv.data();
  rb_nv12.width = kW;
  rb_nv12.height = kH;
  rb_nv12.format = yacut::hal::PixelFormat::nv12;
  rb_nv12.output_color = nv12_dst;
  rb_nv12.color_lut = lut;
  // lavapipe 等软件 Vulkan 实现缺少 NV12/P010 所需的 storage image 格式支持，GPU compute
  // 回读会直接失败；这类半平面打包校验只在硬件 GPU 上执行，软件设备跳过。
  if (renderer.vulkan_context().is_software_device()) {
    GTEST_SKIP() << "软件 Vulkan 设备不支持 NV12/P010 GPU compute 回读";
  }
  ASSERT_TRUE(renderer.context().readback(converted.value().frame, rb_nv12).ok());

  const auto r2y8 = yacut::core::color_math::rgb_to_yuv_coeffs(
      yacut::hal::MatrixCoefficients::bt709, yacut::hal::ColorRange::limited, false);
  const float luma = r2y8.kr * ref_rgb[0] + r2y8.kg * ref_rgb[1] + r2y8.kb * ref_rgb[2];
  const int ref_y8 = static_cast<int>(
      std::lround(std::clamp(r2y8.y_offset + r2y8.y_scale * luma, 0.0F, 1.0F) * 255.0F));
  const int ref_cb8 = static_cast<int>(std::lround(
      std::clamp(r2y8.uv_offset + r2y8.uv_scale * ((ref_rgb[2] - luma) / (2.0F * (1.0F - r2y8.kb))),
                 0.0F, 1.0F) *
      255.0F));
  const int ref_cr8 = static_cast<int>(std::lround(
      std::clamp(r2y8.uv_offset + r2y8.uv_scale * ((ref_rgb[0] - luma) / (2.0F * (1.0F - r2y8.kr))),
                 0.0F, 1.0F) *
      255.0F));
  for (std::size_t i = 0; i < nv12_y.size(); ++i) {
    EXPECT_TRUE(std::abs(static_cast<int>(nv12_y[i]) - ref_y8) <= 3);
  }
  for (std::size_t i = 0; i < nv12_uv.size(); i += 2U) {
    EXPECT_TRUE(std::abs(static_cast<int>(nv12_uv[i + 0U]) - ref_cb8) <= 3);
    EXPECT_TRUE(std::abs(static_cast<int>(nv12_uv[i + 1U]) - ref_cr8) <= 3);
  }

  // 2) P010 GPU Compute 回读验证
  const yacut::hal::ColorInfo p010_dst{yacut::hal::ColorPrimaries::bt2020,
                                       yacut::hal::TransferFunction::pq,
                                       yacut::hal::MatrixCoefficients::bt2020_ncl,
                                       yacut::hal::ColorRange::limited,
                                       yacut::hal::BitDepth::bit10,
                                       yacut::hal::AlphaMode::straight};
  std::vector<std::uint16_t> p010_y(kW * kH, 0U);
  std::vector<std::uint16_t> p010_uv((kW / 2U) * (kH / 2U) * 2U, 0U);
  yacut::hal::ReadbackTarget rb_p010;
  rb_p010.data = reinterpret_cast<std::uint8_t*>(p010_y.data());
  rb_p010.uv_data = reinterpret_cast<std::uint8_t*>(p010_uv.data());
  rb_p010.width = kW;
  rb_p010.height = kH;
  rb_p010.format = yacut::hal::PixelFormat::p010;
  rb_p010.output_color = p010_dst;
  rb_p010.color_lut = lut;
  ASSERT_TRUE(renderer.context().readback(converted.value().frame, rb_p010).ok());

  const auto r2y10 = yacut::core::color_math::rgb_to_yuv_coeffs(
      yacut::hal::MatrixCoefficients::bt2020_ncl, yacut::hal::ColorRange::limited, true);
  const float luma10 = r2y10.kr * ref_rgb[0] + r2y10.kg * ref_rgb[1] + r2y10.kb * ref_rgb[2];
  const int ref_y10 = static_cast<int>(
      std::lround(std::clamp(r2y10.y_offset + r2y10.y_scale * luma10, 0.0F, 1.0F) * 1023.0F));
  const int ref_cb10 = static_cast<int>(std::lround(
      std::clamp(
          r2y10.uv_offset + r2y10.uv_scale * ((ref_rgb[2] - luma10) / (2.0F * (1.0F - r2y10.kb))),
          0.0F, 1.0F) *
      1023.0F));
  const int ref_cr10 = static_cast<int>(std::lround(
      std::clamp(
          r2y10.uv_offset + r2y10.uv_scale * ((ref_rgb[0] - luma10) / (2.0F * (1.0F - r2y10.kr))),
          0.0F, 1.0F) *
      1023.0F));
  for (std::uint16_t y16 : p010_y) {
    EXPECT_TRUE((y16 & 0x3FU) == 0U);
    EXPECT_TRUE(std::abs(static_cast<int>(y16 >> 6U) - ref_y10) <= 8);
  }
  for (std::size_t i = 0; i < p010_uv.size(); i += 2U) {
    EXPECT_TRUE((p010_uv[i + 0U] & 0x3FU) == 0U);
    EXPECT_TRUE((p010_uv[i + 1U] & 0x3FU) == 0U);
    EXPECT_TRUE(std::abs(static_cast<int>(p010_uv[i + 0U] >> 6U) - ref_cb10) <= 8);
    EXPECT_TRUE(std::abs(static_cast<int>(p010_uv[i + 1U] >> 6U) - ref_cr10) <= 8);
  }
}
#endif

TEST(AcesOcioColor, EditorAttachSurfaceDeliversBakedOdtLut) {
  struct RecordingSurface final : public yacut::hal::VideoSurface {
    explicit RecordingSurface(bool passthrough) : passthrough_(passthrough) {}

    yacut::core::Status present(const yacut::core::VideoToken&,
                                const yacut::core::FrameRef&) override {
      return {};
    }
    yacut::hal::SurfaceInfo info() const override { return {64U, 64U}; }
    bool attach_renderer(std::shared_ptr<yacut::hal::IRenderer>) override { return passthrough_; }
    void set_output_color_lut(
        std::shared_ptr<const yacut::core::BakedColorLut3D> lut) noexcept override {
      ++set_lut_calls;
      last_lut = std::move(lut);
    }

    bool passthrough_ = true;
    int set_lut_calls = 0;
    std::shared_ptr<const yacut::core::BakedColorLut3D> last_lut;
  };

  TempColorDir dir("editor_surface_odt");
  write_text(
      dir.path / "patch.svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
  <rect width="64" height="64" fill="#CC8844"/>
</svg>)svg");

  yacut::editor::EditorConfig cfg;
  cfg.resource_root = dir.path.string();
  cfg.asset_opener = std::make_shared<LocalAssetOpener>();
  cfg.working_color_space = yacut::editor::WorkingColorSpace::aces_cg;
  cfg.prefer_gpu = false;
  auto ed_res = yacut::editor::YACutEditor::create(std::move(cfg));
  ASSERT_TRUE(ed_res.has_value());
  auto& ed = *ed_res.value();

  const std::string draft = R"json({
    "version": 1,
    "canvas": {"width": 64, "height": 64},
    "assets": {"img1": "patch.svg"},
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {
            "id": "c1",
            "type": "image",
            "asset": "img1",
            "layer": 0,
            "timeline": {"start": 0, "end": 500}
          }
        ]
      }
    ]
  })json";
  ASSERT_TRUE(ed.load(draft).ok());

  // 1) 直通 Surface：编辑器自动烘焙 ODT 3D LUT 并下发给 Surface。
  auto direct_surface = std::make_shared<RecordingSurface>(true);
  ASSERT_TRUE(ed.attach_surface(direct_surface).ok());
  EXPECT_TRUE(direct_surface->set_lut_calls >= 1);
#if YACUT_HAS_OCIO
  ASSERT_TRUE(direct_surface->last_lut != nullptr);
  EXPECT_TRUE(direct_surface->last_lut->valid());
  EXPECT_EQ(direct_surface->last_lut->edge_size, 65U);
  EXPECT_EQ(direct_surface->last_lut->shaper, yacut::core::ColorShaperMode::acescct);
#endif
  ASSERT_TRUE(ed.detach_target().ok());

  // 2) 非直通 Surface：ODT 3D LUT 交由 ReadbackPresenterAdapter 在回读阶段执行，Surface 收到 nullptr 防双重套用。
  auto cpu_surface = std::make_shared<RecordingSurface>(false);
  ASSERT_TRUE(ed.attach_surface(cpu_surface).ok());
  EXPECT_TRUE(cpu_surface->set_lut_calls >= 1);
  EXPECT_TRUE(cpu_surface->last_lut == nullptr);
  ASSERT_TRUE(ed.detach_target().ok());
}
