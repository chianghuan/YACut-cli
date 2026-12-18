// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/effect/effect_evaluator.hpp"
#include "yacut/effect/effect_package.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/platform/apple/imageio_image_decoder.hpp"
#include "yacut/platform/apple/imageio_image_encoder.hpp"
#include "yacut/platform/apple/metal_renderer.hpp"

namespace {

using yacut::core::ColorRGBA;
using yacut::core::FrameRef;
using yacut::core::VideoToken;
using yacut::effect::DirectUniformEvaluator;
using yacut::effect::EffectPackage;
using yacut::effect::EffectPackageRegistry;
using yacut::effect::EvaluatedArgs;
using yacut::effect::NamedEvaluatedArg;
using yacut::effect::PassDispatch;
using yacut::effect::PassTextureBinding;
using yacut::effect::SystemUniforms;
using yacut::effect::TextureSource;
using yacut::hal::AlphaMode;
using yacut::hal::BitDepth;
using yacut::hal::BuiltinTextureKind;
using yacut::hal::ColorConvertRequest;
using yacut::hal::ColorInfo;
using yacut::hal::ColorPrimaries;
using yacut::hal::ColorRange;
using yacut::hal::CustomShaderRequest;
using yacut::hal::ExternalTexture;
using yacut::hal::GpuTexture;
using yacut::hal::ICustomShaderRenderer;
using yacut::hal::ImageEncodeFormat;
using yacut::hal::ImageEncodeOptions;
using yacut::hal::ImageInput;
using yacut::hal::MatrixCoefficients;
using yacut::hal::PixelFormat;
using yacut::hal::ReadbackTarget;
using yacut::hal::SamplerAddress;
using yacut::hal::SamplerFilter;
using yacut::hal::ShaderProgramDesc;
using yacut::hal::ShaderProgramHandle;
using yacut::hal::ShaderTextureBinding;
using yacut::hal::StaticTextureColorMode;
using yacut::hal::StaticTextureDesc;
using yacut::hal::TextureDescriptor;
using yacut::hal::TextureKind;
using yacut::hal::TransferFunction;
using yacut::platform::apple::ImageIOImageDecoder;
using yacut::platform::apple::ImageIOImageEncoder;
using yacut::platform::apple::MetalRenderer;

struct TempFileGuard {
  std::filesystem::path path;
  ~TempFileGuard() {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove(path, ec);
    }
  }
};

std::filesystem::path burn_wipe_package_path() {
  return std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "packages" /
         "burn_wipe.yafx";
}

ColorInfo linear_working_color() {
  return ColorInfo{ColorPrimaries::bt709, TransferFunction::linear, MatrixCoefficients::identity,
                   ColorRange::full, BitDepth::float16, AlphaMode::premultiplied};
}

ColorInfo sdr_working_color() {
  return ColorInfo{ColorPrimaries::bt709, TransferFunction::srgb, MatrixCoefficients::identity,
                   ColorRange::full, BitDepth::bit8, AlphaMode::premultiplied};
}

SamplerFilter map_filter(yacut::effect::SamplerFilter f) noexcept {
  return f == yacut::effect::SamplerFilter::nearest ? SamplerFilter::nearest
                                                    : SamplerFilter::linear;
}

SamplerAddress map_address(yacut::effect::SamplerAddress a) noexcept {
  switch (a) {
    case yacut::effect::SamplerAddress::repeat:
      return SamplerAddress::repeat;
    case yacut::effect::SamplerAddress::mirrored_repeat:
      return SamplerAddress::mirrored_repeat;
    case yacut::effect::SamplerAddress::clamp_to_edge:
    default:
      return SamplerAddress::clamp_to_edge;
  }
}

// 生成带轻微空间梯度的 BGRA8 测试图，用于同步校验 UV 朝向（左上 (0,0) -> 右下 (1,1)）。
std::vector<std::uint8_t> make_gradient_bgra(std::uint32_t w, std::uint32_t h, bool reddish) {
  std::vector<std::uint8_t> bgra(static_cast<std::size_t>(w) * h * 4U, 255U);
  for (std::uint32_t y = 0; y < h; ++y) {
    const float v = h > 1U ? static_cast<float>(y) / static_cast<float>(h - 1U) : 0.0F;
    for (std::uint32_t x = 0; x < w; ++x) {
      const float u = w > 1U ? static_cast<float>(x) / static_cast<float>(w - 1U) : 0.0F;
      const std::size_t idx = (static_cast<std::size_t>(y) * w + x) * 4U;
      if (reddish) {
        // 深暖红梯度：R 高，G/B 低，且左上偏亮、右下偏深，便于检验 UV 朝向。
        const auto r = static_cast<std::uint8_t>(std::lround(175.0F - 45.0F * v));
        const auto g = static_cast<std::uint8_t>(std::lround(32.0F + 20.0F * u));
        const auto b = static_cast<std::uint8_t>(std::lround(28.0F + 16.0F * (1.0F - u)));
        bgra[idx + 0U] = b;
        bgra[idx + 1U] = g;
        bgra[idx + 2U] = r;
        bgra[idx + 3U] = 255U;
      } else {
        // 深冷蓝到青蓝梯度：B 高，R 低，且左上偏深蓝、右下偏青。
        const auto r = static_cast<std::uint8_t>(std::lround(22.0F + 18.0F * u));
        const auto g = static_cast<std::uint8_t>(std::lround(45.0F + 45.0F * v));
        const auto b = static_cast<std::uint8_t>(std::lround(155.0F - 25.0F * u));
        bgra[idx + 0U] = b;
        bgra[idx + 1U] = g;
        bgra[idx + 2U] = r;
        bgra[idx + 3U] = 255U;
      }
    }
  }
  return bgra;
}

FrameRef upload_working_bgra(MetalRenderer& renderer, const std::vector<std::uint8_t>& bgra,
                             std::uint32_t w, std::uint32_t h, PixelFormat target_fmt,
                             const ColorInfo& target_color) {
  ExternalTexture ext;
  ext.native_handle = bgra.data();
  ext.kind = TextureKind::cpu_buffer;
  ext.format = PixelFormat::bgra8;
  ext.width = w;
  ext.height = h;
  ext.color = ColorInfo{ColorPrimaries::bt709, TransferFunction::srgb, MatrixCoefficients::identity,
                        ColorRange::full, BitDepth::bit8, AlphaMode::straight};
  auto imported = renderer.context().import_texture(ext);
  if (!imported) {
    return {};
  }
  ColorConvertRequest creq;
  creq.input = imported.value().frame;
  creq.output_width = w;
  creq.output_height = h;
  creq.output_format = target_fmt;
  creq.output_color = target_color;
  auto converted = yacut::core::sync_wait(renderer.color_convert_renderer()->render(creq, VideoToken{}));
  if (!converted) {
    return {};
  }
  if (!renderer.context().wait_cpu(converted.value().frame.sync())) {
    return {};
  }
  return converted.value().frame;
}

FrameRef decode_and_upload_package_png(ICustomShaderRenderer& csr,
                                       const std::vector<std::byte>& png_bytes,
                                       StaticTextureColorMode color_mode,
                                       const ColorInfo& working_color) {
  static std::atomic<std::uint64_t> seq{0};
  const std::string unique_name =
      "yacut_test_burn_wipe_noise_" + std::to_string(static_cast<unsigned long>(::getpid())) +
      "_" + std::to_string(seq.fetch_add(1U, std::memory_order_relaxed)) + ".png";
  const std::filesystem::path tmp_path = std::filesystem::temp_directory_path() / unique_name;
  TempFileGuard guard{tmp_path};
  {
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      return {};
    }
    ofs.write(reinterpret_cast<const char*>(png_bytes.data()),
              static_cast<std::streamsize>(png_bytes.size()));
    if (!ofs.good()) {
      return {};
    }
  }

  ImageIOImageDecoder decoder;
  auto decoded = decoder.decode_file(tmp_path.string());
  if (!decoded) {
    return {};
  }
  const auto& img = decoded.value();
  const auto* bgra = static_cast<const std::uint8_t*>(img.frame.payload());
  if (bgra == nullptr || img.width == 0 || img.height == 0) {
    return {};
  }

  std::vector<std::uint8_t> rgba(static_cast<std::size_t>(img.width) * img.height * 4U);
  for (std::uint32_t y = 0; y < img.height; ++y) {
    const std::uint8_t* src_row = bgra + static_cast<std::size_t>(y) * img.stride;
    std::uint8_t* dst_row = rgba.data() + static_cast<std::size_t>(y) * img.width * 4U;
    for (std::uint32_t x = 0; x < img.width; ++x) {
      dst_row[x * 4U + 0U] = src_row[x * 4U + 2U];  // R
      dst_row[x * 4U + 1U] = src_row[x * 4U + 1U];  // G
      dst_row[x * 4U + 2U] = src_row[x * 4U + 0U];  // B
      dst_row[x * 4U + 3U] = src_row[x * 4U + 3U];  // A
    }
  }

  StaticTextureDesc sdesc;
  sdesc.rgba8_pixels = rgba;
  sdesc.width = img.width;
  sdesc.height = img.height;
  sdesc.color_mode = color_mode;
  sdesc.target_working_color = working_color;
  auto uploaded = csr.upload_static_texture(sdesc);
  return uploaded ? uploaded.value() : FrameRef{};
}

std::vector<std::uint8_t> readback_srgb_bgra8(MetalRenderer& renderer, const FrameRef& frame,
                                              std::uint32_t w, std::uint32_t h) {
  std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * 4U, 0U);
  ReadbackTarget rb;
  rb.data = out.data();
  rb.stride = static_cast<std::size_t>(w) * 4U;
  rb.width = w;
  rb.height = h;
  rb.format = PixelFormat::bgra8;
  rb.output_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::srgb,
                              MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8};
  if (!renderer.context().readback(frame, rb).ok()) {
    return {};
  }
  return out;
}

ShaderProgramDesc make_burn_wipe_program_desc(const EffectPackage& pkg, PixelFormat out_fmt,
                                              bool force_msl_fallback,
                                              std::string cache_key_suffix = {}) {
  ShaderProgramDesc pdesc;
  pdesc.cache_key = pkg.sha256 + ":entry" + cache_key_suffix;
  if (!force_msl_fallback) {
    pdesc.metal_lib = pkg.entry_shader.metal_macos_lib;
  }
  pdesc.metal_msl = pkg.entry_shader.metal_msl;
  pdesc.entry_point = pkg.entry_shader.entry_point;
  pdesc.ubo_binding = pkg.manifest.uniform_buffer.binding;
  pdesc.ubo_size_bytes = pkg.manifest.uniform_buffer.size_bytes;
  for (const auto& slot : pkg.manifest.textures) {
    pdesc.texture_bindings.push_back(slot.binding);
  }
  pdesc.output_format = out_fmt;
  return pdesc;
}

std::vector<std::uint8_t> render_burn_wipe_frame(MetalRenderer& renderer,
                                                 const EffectPackage& pkg,
                                                 ShaderProgramHandle program,
                                                 const FrameRef& tex_a, const FrameRef& tex_b,
                                                 const FrameRef& tex_noise, std::uint32_t w,
                                                 std::uint32_t h, float progress,
                                                 PixelFormat out_fmt,
                                                 const ColorInfo& out_color,
                                                 bool working_linear) {
  DirectUniformEvaluator evaluator;
  SystemUniforms sys;
  sys.progress = progress;
  sys.duration_sec = 1.0F;
  sys.width = static_cast<float>(w);
  sys.height = static_cast<float>(h);

  EvaluatedArgs args;
  args.push_back(NamedEvaluatedArg{"intensity", 1.2});
  args.push_back(NamedEvaluatedArg{"edge_width", 0.08});
  args.push_back(NamedEvaluatedArg{"edge_color", ColorRGBA{1.0, 0.45, 0.1, 1.0}});

  auto plan = evaluator.evaluate(pkg, sys, args, working_linear);
  if (!plan || plan.value().passes.empty()) {
    return {};
  }
  const PassDispatch& pass = plan.value().passes[0];

  std::vector<ShaderTextureBinding> bindings;
  bindings.reserve(pass.textures.size());
  for (const PassTextureBinding& tb : pass.textures) {
    ShaderTextureBinding b;
    b.binding = tb.binding;
    b.filter = map_filter(tb.filter);
    b.address = map_address(tb.address);
    if (tb.source == TextureSource::input_a) {
      b.texture = tex_a;
    } else if (tb.source == TextureSource::input_b) {
      b.texture = tex_b;
    } else if (tb.source == TextureSource::package_asset) {
      b.texture = tex_noise;
    }
    bindings.push_back(std::move(b));
  }

  CustomShaderRequest req;
  req.program = program;
  req.textures = bindings;
  req.uniform_bytes = pass.uniform_bytes;
  req.output = TextureDescriptor{TextureKind::native_texture, out_fmt, w, h};
  req.output_color = out_color;

  auto res = yacut::core::sync_wait(renderer.custom_shader_renderer()->render(req, VideoToken{}));
  if (!res) {
    return {};
  }
  return readback_srgb_bgra8(renderer, res.value().frame, w, h);
}

int pixel_l1_diff(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b,
                  std::size_t px_idx) {
  const std::size_t off = px_idx * 4U;
  return std::abs(static_cast<int>(a[off + 0U]) - static_cast<int>(b[off + 0U])) +
         std::abs(static_cast<int>(a[off + 1U]) - static_cast<int>(b[off + 1U])) +
         std::abs(static_cast<int>(a[off + 2U]) - static_cast<int>(b[off + 2U]));
}

void verify_burn_wipe_pixels(MetalRenderer& renderer, const EffectPackage& pkg,
                             PixelFormat out_fmt, const ColorInfo& out_color,
                             bool working_linear, bool dump_preview_if_requested) {
  auto* csr = renderer.custom_shader_renderer();
  ASSERT_TRUE(csr != nullptr);

  constexpr std::uint32_t kW = 320;
  constexpr std::uint32_t kH = 180;

  const auto bgra_a = make_gradient_bgra(kW, kH, /*reddish=*/true);
  const auto bgra_b = make_gradient_bgra(kW, kH, /*reddish=*/false);
  const FrameRef tex_a = upload_working_bgra(renderer, bgra_a, kW, kH, out_fmt, out_color);
  const FrameRef tex_b = upload_working_bgra(renderer, bgra_b, kW, kH, out_fmt, out_color);
  ASSERT_TRUE(tex_a.valid());
  ASSERT_TRUE(tex_b.valid());

  const auto noise_it = pkg.assets.find("assets/noise_mask.png");
  ASSERT_TRUE(noise_it != pkg.assets.end());
  const FrameRef tex_noise = decode_and_upload_package_png(
      *csr, noise_it->second, StaticTextureColorMode::data, out_color);
  ASSERT_TRUE(tex_noise.valid());

  auto prog = csr->load_program(make_burn_wipe_program_desc(pkg, out_fmt, false));
  ASSERT_TRUE(prog.has_value());
  ASSERT_TRUE(prog.value() != yacut::hal::kInvalidShaderProgram);

  const std::array<float, 5> progresses{0.0F, 0.25F, 0.5F, 0.75F, 1.0F};
  std::array<std::vector<std::uint8_t>, 5> frames;
  for (std::size_t i = 0; i < progresses.size(); ++i) {
    frames[i] = render_burn_wipe_frame(renderer, pkg, prog.value(), tex_a, tex_b, tex_noise, kW,
                                       kH, progresses[i], out_fmt, out_color, working_linear);
    ASSERT_EQ(frames[i].size(), static_cast<std::size_t>(kW) * kH * 4U);
  }

  // 1) progress = 0.0 严格匹配 A（含左上与右下梯度校验 UV 朝向未上下颠倒）。
  std::size_t max_diff_p0 = 0;
  for (std::size_t p = 0; p < static_cast<std::size_t>(kW) * kH; ++p) {
    const auto d = static_cast<std::size_t>(pixel_l1_diff(frames[0], bgra_a, p));
    max_diff_p0 = std::max(max_diff_p0, d);
  }
  EXPECT_TRUE(max_diff_p0 <= 9U);
  // 左上角 (0,0) R 应明显高于右下角 (W-1, H-1) R（约 220 vs 170），验证顶部 (0,0) UV 朝向正确。
  const std::size_t tl_off = 0U;
  const std::size_t br_off = (static_cast<std::size_t>(kH - 1U) * kW + (kW - 1U)) * 4U;
  EXPECT_TRUE(static_cast<int>(frames[0][tl_off + 2U]) >
              static_cast<int>(frames[0][br_off + 2U]) + 30);

  // 2) progress = 1.0 严格匹配 B（含右下 G 明显高于左上 G 校验 UV 朝向）。
  std::size_t max_diff_p1 = 0;
  for (std::size_t p = 0; p < static_cast<std::size_t>(kW) * kH; ++p) {
    const auto d = static_cast<std::size_t>(pixel_l1_diff(frames[4], bgra_b, p));
    max_diff_p1 = std::max(max_diff_p1, d);
  }
  EXPECT_TRUE(max_diff_p1 <= 9U);
  EXPECT_TRUE(static_cast<int>(frames[4][br_off + 1U]) >
              static_cast<int>(frames[4][tl_off + 1U]) + 35);

  // 3) progress = 0.5 必须同时包含：纯 A 区、纯 B 区，以及明亮暖橙色燃烧边（R > G > B 且显著高于 A/B）。
  std::size_t near_a_count = 0;
  std::size_t near_b_count = 0;
  std::size_t glow_edge_count = 0;
  const std::size_t total_px = static_cast<std::size_t>(kW) * kH;
  for (std::size_t p = 0; p < total_px; ++p) {
    const std::size_t off = p * 4U;
    const int b = frames[2][off + 0U];
    const int g = frames[2][off + 1U];
    const int r = frames[2][off + 2U];
    const int a_r = bgra_a[off + 2U];
    const int b_r = bgra_b[off + 2U];
    const int a_g = bgra_a[off + 1U];
    const int b_g = bgra_b[off + 1U];
    if (pixel_l1_diff(frames[2], bgra_a, p) <= 15) {
      ++near_a_count;
    } else if (pixel_l1_diff(frames[2], bgra_b, p) <= 15) {
      ++near_b_count;
    }
    // 暖橙色辉光边：R > G > B 且 R、G 被显著抬升超过 A 与 B。
    if (r > g + 15 && g > b + 10 && r >= std::max(a_r, b_r) + 25 &&
        g >= std::max(a_g, b_g) + 25) {
      ++glow_edge_count;
    }
  }
  EXPECT_TRUE(near_a_count > total_px / 10U);
  EXPECT_TRUE(near_b_count > total_px / 10U);
  EXPECT_TRUE(glow_edge_count > 50U);

  // 4) 跨 0.0 -> 0.25 -> 0.5 -> 0.75 -> 1.0，偏向 B 的像素比例单调递增。
  std::array<std::size_t, 5> closer_to_b{};
  for (std::size_t i = 0; i < 5U; ++i) {
    for (std::size_t p = 0; p < total_px; ++p) {
      if (pixel_l1_diff(frames[i], bgra_b, p) < pixel_l1_diff(frames[i], bgra_a, p)) {
        ++closer_to_b[i];
      }
    }
  }
  EXPECT_TRUE(closer_to_b[0] < closer_to_b[1]);
  EXPECT_TRUE(closer_to_b[1] < closer_to_b[2]);
  EXPECT_TRUE(closer_to_b[2] < closer_to_b[3]);
  EXPECT_TRUE(closer_to_b[3] < closer_to_b[4]);

  // 5) 可选导出 5 帧横向拼接接触表 PNG 供人工目视审查。
  if (dump_preview_if_requested) {
    const char* dump_dir_env = std::getenv("YACUT_DUMP_CUSTOM_SHADER_PREVIEW_DIR");
    if (dump_dir_env != nullptr && dump_dir_env[0] != '\0') {
      constexpr std::uint32_t kGap = 4;
      const std::uint32_t sheet_w = kW * 5U + kGap * 4U;
      const std::uint32_t sheet_h = kH;
      std::vector<std::uint8_t> sheet(static_cast<std::size_t>(sheet_w) * sheet_h * 4U, 24U);
      for (std::size_t p = 0; p < static_cast<std::size_t>(sheet_w) * sheet_h; ++p) {
        sheet[p * 4U + 3U] = 255U;
      }
      for (std::uint32_t i = 0; i < 5U; ++i) {
        const std::uint32_t x_off = i * (kW + kGap);
        for (std::uint32_t y = 0; y < kH; ++y) {
          const std::uint8_t* src_row = frames[i].data() + static_cast<std::size_t>(y) * kW * 4U;
          std::uint8_t* dst_row =
              sheet.data() + (static_cast<std::size_t>(y) * sheet_w + x_off) * 4U;
          std::memcpy(dst_row, src_row, static_cast<std::size_t>(kW) * 4U);
        }
      }
      std::error_code ec;
      const std::filesystem::path out_dir(dump_dir_env);
      std::filesystem::create_directories(out_dir, ec);
      const std::filesystem::path out_png = out_dir / "burn_wipe_metal_contact_sheet.png";
      ImageIOImageEncoder encoder;
      ImageInput img;
      img.data = sheet.data();
      img.width = sheet_w;
      img.height = sheet_h;
      img.stride = sheet_w * 4U;
      img.format = PixelFormat::bgra8;
      ImageEncodeOptions eopts;
      eopts.format = ImageEncodeFormat::png;
      ASSERT_TRUE(encoder.encode_to_file(img, out_png.string(), eopts).ok());
    }
  }
}

}  // namespace

TEST(metal_custom_shader, RendersBurnWipeRgba16fLinearAndBgra8Sdr) {
  MetalRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  EffectPackageRegistry registry;
  auto loaded = registry.load_from_path(burn_wipe_package_path());
  ASSERT_TRUE(loaded.has_value());
  const EffectPackage& pkg = *loaded.value();

  verify_burn_wipe_pixels(renderer, pkg, PixelFormat::rgba16f, linear_working_color(),
                          /*working_linear=*/true, /*dump_preview_if_requested=*/true);
  verify_burn_wipe_pixels(renderer, pkg, PixelFormat::bgra8, sdr_working_color(),
                          /*working_linear=*/false, /*dump_preview_if_requested=*/false);
}

TEST(metal_custom_shader, MslFallbackMatchesMetallibPixelsExactly) {
  MetalRenderer renderer;
  if (!renderer.valid()) {
    return;
  }
  auto* csr = renderer.custom_shader_renderer();
  ASSERT_TRUE(csr != nullptr);

  EffectPackageRegistry registry;
  auto loaded = registry.load_from_path(burn_wipe_package_path());
  ASSERT_TRUE(loaded.has_value());
  const EffectPackage& pkg = *loaded.value();

  constexpr std::uint32_t kW = 160;
  constexpr std::uint32_t kH = 90;
  const ColorInfo out_color = linear_working_color();
  const auto bgra_a = make_gradient_bgra(kW, kH, true);
  const auto bgra_b = make_gradient_bgra(kW, kH, false);
  const FrameRef tex_a = upload_working_bgra(renderer, bgra_a, kW, kH, PixelFormat::rgba16f, out_color);
  const FrameRef tex_b = upload_working_bgra(renderer, bgra_b, kW, kH, PixelFormat::rgba16f, out_color);
  const auto noise_it = pkg.assets.find("assets/noise_mask.png");
  ASSERT_TRUE(noise_it != pkg.assets.end());
  const FrameRef tex_noise =
      decode_and_upload_package_png(*csr, noise_it->second, StaticTextureColorMode::data, out_color);
  ASSERT_TRUE(tex_a.valid() && tex_b.valid() && tex_noise.valid());

  auto h_lib = csr->load_program(
      make_burn_wipe_program_desc(pkg, PixelFormat::rgba16f, /*force_msl_fallback=*/false, ":lib"));
  auto h_msl = csr->load_program(
      make_burn_wipe_program_desc(pkg, PixelFormat::rgba16f, /*force_msl_fallback=*/true, ":msl"));
  ASSERT_TRUE(h_lib.has_value());
  ASSERT_TRUE(h_msl.has_value());
  EXPECT_NE(h_lib.value(), h_msl.value());

  // 损坏 .metallib 字节流也必须平滑回退到 metal_msl。
  const std::array<std::byte, 16> bogus_lib{std::byte{0xDE}, std::byte{0xAD}, std::byte{0xBE},
                                            std::byte{0xEF}};
  auto bad_lib_desc =
      make_burn_wipe_program_desc(pkg, PixelFormat::rgba16f, /*force_msl_fallback=*/true, ":corrupt");
  bad_lib_desc.metal_lib = bogus_lib;
  auto h_corrupt = csr->load_program(bad_lib_desc);
  ASSERT_TRUE(h_corrupt.has_value());

  const auto px_lib = render_burn_wipe_frame(renderer, pkg, h_lib.value(), tex_a, tex_b, tex_noise,
                                             kW, kH, 0.5F, PixelFormat::rgba16f, out_color, true);
  const auto px_msl = render_burn_wipe_frame(renderer, pkg, h_msl.value(), tex_a, tex_b, tex_noise,
                                             kW, kH, 0.5F, PixelFormat::rgba16f, out_color, true);
  const auto px_corrupt = render_burn_wipe_frame(renderer, pkg, h_corrupt.value(), tex_a, tex_b,
                                                 tex_noise, kW, kH, 0.5F, PixelFormat::rgba16f,
                                                 out_color, true);
  ASSERT_EQ(px_lib.size(), px_msl.size());
  ASSERT_EQ(px_lib.size(), px_corrupt.size());
  EXPECT_EQ(px_lib, px_msl);
  EXPECT_EQ(px_lib, px_corrupt);
}

TEST(metal_custom_shader, ProgramCacheDedupResetPoolsAndUnloadLifecycle) {
  MetalRenderer renderer;
  if (!renderer.valid()) {
    return;
  }
  auto* csr = renderer.custom_shader_renderer();
  ASSERT_TRUE(csr != nullptr);

  EffectPackageRegistry registry;
  auto loaded = registry.load_from_path(burn_wipe_package_path());
  ASSERT_TRUE(loaded.has_value());
  const EffectPackage& pkg = *loaded.value();

  const auto desc_16f = make_burn_wipe_program_desc(pkg, PixelFormat::rgba16f, false, ":lifecycle");
  const auto desc_bgra = make_burn_wipe_program_desc(pkg, PixelFormat::bgra8, false, ":lifecycle");

  auto h1 = csr->load_program(desc_16f);
  auto h2 = csr->load_program(desc_16f);
  auto h3 = csr->load_program(desc_bgra);
  ASSERT_TRUE(h1.has_value());
  ASSERT_TRUE(h2.has_value());
  ASSERT_TRUE(h3.has_value());
  EXPECT_EQ(h1.value(), h2.value());
  EXPECT_NE(h1.value(), h3.value());

  // reset_pools() 仅清纹理池，不得销毁已加载的着色器管线。
  renderer.reset_pools();

  auto black = csr->builtin_texture(BuiltinTextureKind::black);
  auto white = csr->builtin_texture(BuiltinTextureKind::white);
  ASSERT_TRUE(black.has_value() && white.has_value());

  const auto px_after_reset =
      render_burn_wipe_frame(renderer, pkg, h1.value(), white.value(), black.value(), white.value(),
                             16, 16, 0.0F, PixelFormat::rgba16f, linear_working_color(), true);
  ASSERT_EQ(px_after_reset.size(), 16U * 16U * 4U);
  EXPECT_TRUE(px_after_reset[0] >= 250U);

  // unload_program 移除句柄后再次 render 应报错；重复 unload / 无效句柄为空操作。
  csr->unload_program(yacut::hal::kInvalidShaderProgram);
  csr->unload_program(h1.value());
  csr->unload_program(h1.value());

  std::array<std::byte, 48> zero_ubo{};
  std::array<ShaderTextureBinding, 3> bindings{{
      {1U, white.value(), SamplerFilter::linear, SamplerAddress::clamp_to_edge},
      {2U, black.value(), SamplerFilter::linear, SamplerAddress::clamp_to_edge},
      {3U, white.value(), SamplerFilter::linear, SamplerAddress::repeat},
  }};
  CustomShaderRequest req;
  req.program = h1.value();
  req.textures = bindings;
  req.uniform_bytes = zero_ubo;
  req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::rgba16f, 16, 16};
  req.output_color = linear_working_color();
  auto failed = yacut::core::sync_wait(csr->render(req, VideoToken{}));
  EXPECT_FALSE(failed.has_value());
}

TEST(metal_custom_shader, BuiltinTexturesAndStaticTextureColorModes) {
  MetalRenderer renderer;
  if (!renderer.valid()) {
    return;
  }
  auto* csr = renderer.custom_shader_renderer();
  ASSERT_TRUE(csr != nullptr);

  // 最小直通采样着色器，用于直接检验 builtin 纹理与 data vs working_color (sRGB->linear) 采样值。
  static constexpr const char* kPassThroughMsl = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct frag_in { float2 v_uv [[user(locn0)]]; };
struct frag_out { float4 out_color [[color(0)]]; };
fragment frag_out frag_main(frag_in in [[stage_in]],
                            texture2d<float> u_src [[texture(1)]],
                            sampler u_src_smplr [[sampler(1)]]) {
  frag_out o;
  o.out_color = u_src.sample(u_src_smplr, in.v_uv);
  return o;
}
)MSL";

  ShaderProgramDesc p_bgra;
  p_bgra.cache_key = "test_passthrough_bgra";
  p_bgra.metal_msl = kPassThroughMsl;
  p_bgra.entry_point = "frag_main";
  p_bgra.texture_bindings = {1U};
  p_bgra.output_format = PixelFormat::bgra8;
  auto h_bgra = csr->load_program(p_bgra);
  ASSERT_TRUE(h_bgra.has_value());

  auto sample_bgra8 = [&](const FrameRef& tex) -> std::array<std::uint8_t, 4> {
    std::array<ShaderTextureBinding, 1> b{{
        {1U, tex, SamplerFilter::nearest, SamplerAddress::clamp_to_edge},
    }};
    CustomShaderRequest req;
    req.program = h_bgra.value();
    req.textures = b;
    req.output = TextureDescriptor{TextureKind::cpu_buffer, PixelFormat::bgra8, 4, 4};
    req.output_color = sdr_working_color();
    auto res = yacut::core::sync_wait(csr->render(req, VideoToken{}));
    if (!res) {
      return {123, 123, 123, 123};
    }
    const auto* gpu = res.value().frame.as<GpuTexture>();
    const auto* px = static_cast<const std::uint8_t*>(gpu->native_texture);
    return {px[2], px[1], px[0], px[3]};  // RGBA
  };

  auto t_black = csr->builtin_texture(BuiltinTextureKind::black);
  auto t_white = csr->builtin_texture(BuiltinTextureKind::white);
  auto t_trans = csr->builtin_texture(BuiltinTextureKind::transparent);
  ASSERT_TRUE(t_black.has_value() && t_white.has_value() && t_trans.has_value());
  EXPECT_EQ(t_black.value().as<GpuTexture>()->width, 1U);
  EXPECT_EQ(t_black.value().as<GpuTexture>()->height, 1U);

  const auto rgba_black = sample_bgra8(t_black.value());
  const auto rgba_white = sample_bgra8(t_white.value());
  const auto rgba_trans = sample_bgra8(t_trans.value());
  EXPECT_EQ(rgba_black[0], 0U);
  EXPECT_EQ(rgba_black[1], 0U);
  EXPECT_EQ(rgba_black[2], 0U);
  EXPECT_EQ(rgba_black[3], 255U);
  EXPECT_EQ(rgba_white[0], 255U);
  EXPECT_EQ(rgba_white[1], 255U);
  EXPECT_EQ(rgba_white[2], 255U);
  EXPECT_EQ(rgba_white[3], 255U);
  EXPECT_EQ(rgba_trans[0], 0U);
  EXPECT_EQ(rgba_trans[1], 0U);
  EXPECT_EQ(rgba_trans[2], 0U);
  EXPECT_EQ(rgba_trans[3], 0U);

  // 验证 StaticTextureColorMode::data vs working_color（线性工作空间走硬件 sRGB->linear 解码）。
  ShaderProgramDesc p_16f = p_bgra;
  p_16f.cache_key = "test_passthrough_16f";
  p_16f.output_format = PixelFormat::rgba16f;
  auto h_16f = csr->load_program(p_16f);
  ASSERT_TRUE(h_16f.has_value());

  const std::array<std::uint8_t, 4> mid_gray{128U, 128U, 128U, 255U};
  StaticTextureDesc d_data;
  d_data.rgba8_pixels = mid_gray;
  d_data.width = 1;
  d_data.height = 1;
  d_data.color_mode = StaticTextureColorMode::data;
  d_data.target_working_color = linear_working_color();
  auto tex_data = csr->upload_static_texture(d_data);
  ASSERT_TRUE(tex_data.has_value());

  StaticTextureDesc d_color = d_data;
  d_color.color_mode = StaticTextureColorMode::working_color;
  auto tex_color = csr->upload_static_texture(d_color);
  ASSERT_TRUE(tex_color.has_value());

  // 无效字节长度必须拒绝。
  StaticTextureDesc d_bad = d_data;
  d_bad.width = 2;
  d_bad.height = 2;
  EXPECT_FALSE(csr->upload_static_texture(d_bad).has_value());

  auto sample_linear_readback_r = [&](const FrameRef& tex) -> int {
    std::array<ShaderTextureBinding, 1> b{{
        {1U, tex, SamplerFilter::nearest, SamplerAddress::clamp_to_edge},
    }};
    CustomShaderRequest req;
    req.program = h_16f.value();
    req.textures = b;
    req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::rgba16f, 4, 4};
    req.output_color = linear_working_color();
    auto res = yacut::core::sync_wait(csr->render(req, VideoToken{}));
    if (!res) {
      return -1;
    }
    const auto bgra = readback_srgb_bgra8(renderer, res.value().frame, 4, 4);
    return bgra.empty() ? -1 : static_cast<int>(bgra[2]);
  };

  // data: 128/255 ≈ 0.502 作为线性值写入 rgba16f -> sRGB OETF 回读约 188。
  // working_color: 硬件 RGBA8Unorm_sRGB 解码 sRGB(128) ≈ 0.216 -> sRGB OETF 回读还原约 128。
  const int r_data = sample_linear_readback_r(tex_data.value());
  const int r_color = sample_linear_readback_r(tex_color.value());
  EXPECT_NEAR(r_data, 188, 3);
  EXPECT_NEAR(r_color, 128, 3);
  EXPECT_EQ(tex_color.value().as<GpuTexture>()->color.alpha, AlphaMode::straight);
}

TEST(metal_custom_shader, LargeUboBufferAndBindingValidation) {
  MetalRenderer renderer;
  if (!renderer.valid()) {
    return;
  }
  auto* csr = renderer.custom_shader_renderer();
  ASSERT_TRUE(csr != nullptr);

  // 8192 B (> 4096 B) UBO，迫使后端走 newBufferWithBytes: + setFragmentBuffer: 路径，
  // 并读取尾部槽位验证整块大 UBO 完整送达 GPU。
  static constexpr const char* kLargeUboMsl = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct BigParams {
  float4 entries[512];
};
struct frag_in { float2 v_uv [[user(locn0)]]; };
struct frag_out { float4 out_color [[color(0)]]; };
fragment frag_out frag_main(frag_in in [[stage_in]],
                            constant BigParams& p [[buffer(0)]]) {
  frag_out o;
  o.out_color = p.entries[511];
  return o;
}
)MSL";

  constexpr std::uint32_t kBigUboBytes = 512U * 16U;  // 8192 bytes (> 4096 inline threshold)
  ShaderProgramDesc big_desc;
  big_desc.cache_key = "test_large_ubo_8192";
  big_desc.metal_msl = kLargeUboMsl;
  big_desc.entry_point = "frag_main";
  big_desc.ubo_binding = 0U;
  big_desc.ubo_size_bytes = kBigUboBytes;
  big_desc.output_format = PixelFormat::bgra8;
  auto h_big = csr->load_program(big_desc);
  ASSERT_TRUE(h_big.has_value());

  std::vector<std::byte> ubo(kBigUboBytes, std::byte{0});
  const std::array<float, 4> tail_color{0.25F, 0.75F, 0.50F, 1.0F};
  std::memcpy(ubo.data() + (511U * 16U), tail_color.data(), sizeof(tail_color));

  CustomShaderRequest req;
  req.program = h_big.value();
  req.uniform_bytes = ubo;
  req.output = TextureDescriptor{TextureKind::cpu_buffer, PixelFormat::bgra8, 4, 4};
  req.output_color = sdr_working_color();
  auto res = yacut::core::sync_wait(csr->render(req, VideoToken{}));
  ASSERT_TRUE(res.has_value());
  const auto* gpu = res.value().frame.as<GpuTexture>();
  const auto* px = static_cast<const std::uint8_t*>(gpu->native_texture);
  // BGRA8: B ≈ 128, G ≈ 191, R ≈ 64, A = 255
  EXPECT_NEAR(px[0], 128, 2);
  EXPECT_NEAR(px[1], 191, 2);
  EXPECT_NEAR(px[2], 64, 2);
  EXPECT_EQ(px[3], 255U);

  // 校验 UBO 超 16 KB 上限、越界槽位、重复纹理槽位、纹理与 UBO 槽位冲突均在 load_program 拒绝。
  ShaderProgramDesc bad_ubo_size = big_desc;
  bad_ubo_size.cache_key = "bad_ubo_size";
  bad_ubo_size.ubo_size_bytes = 16385U;
  EXPECT_FALSE(csr->load_program(bad_ubo_size).has_value());

  ShaderProgramDesc bad_ubo_slot = big_desc;
  bad_ubo_slot.cache_key = "bad_ubo_slot";
  bad_ubo_slot.ubo_binding = 31U;
  EXPECT_FALSE(csr->load_program(bad_ubo_slot).has_value());

  ShaderProgramDesc bad_tex_slot = big_desc;
  bad_tex_slot.cache_key = "bad_tex_slot";
  bad_tex_slot.texture_bindings = {16U};
  EXPECT_FALSE(csr->load_program(bad_tex_slot).has_value());

  ShaderProgramDesc dup_tex_slot = big_desc;
  dup_tex_slot.cache_key = "dup_tex_slot";
  dup_tex_slot.texture_bindings = {1U, 1U};
  EXPECT_FALSE(csr->load_program(dup_tex_slot).has_value());

  ShaderProgramDesc overlap_slot = big_desc;
  overlap_slot.cache_key = "overlap_slot";
  overlap_slot.ubo_binding = 2U;
  overlap_slot.texture_bindings = {2U};
  EXPECT_FALSE(csr->load_program(overlap_slot).has_value());

  // 校验 render() 对纹理槽位执行严格 1:1 匹配（多余纹理或槽位号不匹配必须拒绝）。
  auto white = csr->builtin_texture(BuiltinTextureKind::white);
  ASSERT_TRUE(white.has_value());
  std::array<ShaderTextureBinding, 1> extra_tex{{
      {1U, white.value(), SamplerFilter::linear, SamplerAddress::clamp_to_edge},
  }};
  CustomShaderRequest bad_extra_req = req;
  bad_extra_req.textures = extra_tex;
  EXPECT_FALSE(yacut::core::sync_wait(csr->render(bad_extra_req, VideoToken{})).has_value());

  // 校验短 uniform_bytes 必须拒绝。
  CustomShaderRequest short_ubo_req = req;
  short_ubo_req.uniform_bytes = std::span<const std::byte>(ubo.data(), 1024U);
  EXPECT_FALSE(yacut::core::sync_wait(csr->render(short_ubo_req, VideoToken{})).has_value());

  // 校验 ubo_size_bytes == 0 时即便传入非空 uniform_bytes 也会安全跳过 UBO 绑定。
  static constexpr const char* kNoUboMsl = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct frag_in { float2 v_uv [[user(locn0)]]; };
struct frag_out { float4 out_color [[color(0)]]; };
fragment frag_out frag_main(frag_in in [[stage_in]],
                            texture2d<float> u_src [[texture(1)]],
                            sampler u_src_smplr [[sampler(1)]]) {
  frag_out o;
  o.out_color = u_src.sample(u_src_smplr, in.v_uv);
  return o;
}
)MSL";
  ShaderProgramDesc no_ubo_desc;
  no_ubo_desc.cache_key = "test_no_ubo_strict_tex";
  no_ubo_desc.metal_msl = kNoUboMsl;
  no_ubo_desc.ubo_size_bytes = 0U;
  no_ubo_desc.texture_bindings = {1U};
  no_ubo_desc.output_format = PixelFormat::bgra8;
  auto h_no_ubo = csr->load_program(no_ubo_desc);
  ASSERT_TRUE(h_no_ubo.has_value());

  CustomShaderRequest no_ubo_req;
  no_ubo_req.program = h_no_ubo.value();
  no_ubo_req.textures = extra_tex;
  no_ubo_req.uniform_bytes = ubo;  // 非空但程序声明 ubo_size_bytes == 0，应安全忽略
  no_ubo_req.output = TextureDescriptor{TextureKind::cpu_buffer, PixelFormat::bgra8, 4, 4};
  no_ubo_req.output_color = sdr_working_color();
  EXPECT_TRUE(yacut::core::sync_wait(csr->render(no_ubo_req, VideoToken{})).has_value());

  // 缺少期望纹理绑定或绑定到错误槽位（如 binding 2）必须拒绝。
  CustomShaderRequest missing_tex_req = no_ubo_req;
  missing_tex_req.textures = {};
  EXPECT_FALSE(yacut::core::sync_wait(csr->render(missing_tex_req, VideoToken{})).has_value());

  std::array<ShaderTextureBinding, 1> wrong_slot_tex{{
      {2U, white.value(), SamplerFilter::linear, SamplerAddress::clamp_to_edge},
  }};
  CustomShaderRequest wrong_slot_req = no_ubo_req;
  wrong_slot_req.textures = wrong_slot_tex;
  EXPECT_FALSE(yacut::core::sync_wait(csr->render(wrong_slot_req, VideoToken{})).has_value());
}
