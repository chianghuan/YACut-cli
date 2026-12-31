// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/color_analysis.hpp"
#include "yacut/core/color_math.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/cube_lut.hpp"
#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/draft/draft_model.hpp"
#include "yacut/draft/draft_validator.hpp"
#include "yacut/editor/ops/ops.hpp"
#include "yacut/effect/effect_package.hpp"
#include "yacut/effect/lua_effect_evaluator.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/platform/common/cpu_renderer.hpp"

#ifdef __APPLE__
#include "yacut/platform/apple/metal_renderer.hpp"
#endif

namespace {

using yacut::core::BakedColorLut3D;
using yacut::core::ColorPrimaries;
using yacut::core::ColorShaperMode;
using yacut::core::EffectOp;
using yacut::core::EvaluatedInput;
using yacut::core::ExecStatus;
using yacut::core::FrameRef;
using yacut::core::LookLutSpace;
using yacut::core::NamedEvaluatedParam;
using yacut::core::NodeOutputs;
using yacut::core::Vec3;
using yacut::core::VideoToken;
using yacut::core::bake_look_cube_lut;
using yacut::core::evaluate_look_lut;
using yacut::core::fit_shot_match_cube_lut;
using yacut::core::parse_cube_lut_text;
using yacut::core::sync_wait;
using yacut::draft::DraftDocument;
using yacut::draft::ValidationOptions;
using yacut::draft::ValidationReport;
using yacut::draft::parse_draft;
using yacut::draft::serialize_draft;
using yacut::draft::validate_draft_json;
using yacut::editor::AssetEntry;
using yacut::editor::CpuTextureStorage;
using yacut::editor::EditorRuntime;
using yacut::editor::OpContext;
using yacut::editor::eval_effect;
using yacut::hal::AlphaMode;
using yacut::hal::BitDepth;
using yacut::hal::ColorConvertRequest;
using yacut::hal::ColorInfo;
using yacut::hal::ColorRange;
using yacut::hal::ExternalTexture;
using yacut::hal::GpuTexture;
using yacut::hal::MatrixCoefficients;
using yacut::hal::PixelFormat;
using yacut::hal::ReadbackTarget;
using yacut::hal::TextureKind;
using yacut::hal::TransferFunction;
using yacut::platform::common::DesktopCpuRenderer;

std::string make_identity_cube_text(std::uint32_t n) {
  std::ostringstream oss;
  oss << "TITLE \"Identity\"\n";
  oss << "LUT_3D_SIZE " << n << "\n";
  oss << "DOMAIN_MIN 0.0 0.0 0.0\n";
  oss << "DOMAIN_MAX 1.0 1.0 1.0\n";
  const float inv = 1.0F / static_cast<float>(n - 1U);
  for (std::uint32_t b = 0; b < n; ++b) {
    for (std::uint32_t g = 0; g < n; ++g) {
      for (std::uint32_t r = 0; r < n; ++r) {
        oss << (static_cast<float>(r) * inv) << ' ' << (static_cast<float>(g) * inv) << ' '
            << (static_cast<float>(b) * inv) << '\n';
      }
    }
  }
  return oss.str();
}

std::string make_warm_shift_cube_text(std::uint32_t n) {
  std::ostringstream oss;
  oss << "TITLE \"WarmShift\"\n";
  oss << "LUT_3D_SIZE " << n << "\n";
  oss << "DOMAIN_MIN 0.0 0.0 0.0\n";
  oss << "DOMAIN_MAX 1.0 1.0 1.0\n";
  const float inv = 1.0F / static_cast<float>(n - 1U);
  for (std::uint32_t b = 0; b < n; ++b) {
    for (std::uint32_t g = 0; g < n; ++g) {
      for (std::uint32_t r = 0; r < n; ++r) {
        const float rf = std::clamp(static_cast<float>(r) * inv * 1.15F, 0.0F, 1.0F);
        const float gf = std::clamp(static_cast<float>(g) * inv * 0.98F, 0.0F, 1.0F);
        const float bf = std::clamp(static_cast<float>(b) * inv * 0.80F, 0.0F, 1.0F);
        oss << rf << ' ' << gf << ' ' << bf << '\n';
      }
    }
  }
  return oss.str();
}

bool has_issue_code(const ValidationReport& report, const std::string& code) {
  for (const auto& issue : report.issues) {
    if (issue.code == code) {
      return true;
    }
  }
  return false;
}

FrameRef make_cpu_bgra_frame(OpContext& ctx, std::uint32_t w, std::uint32_t h,
                             const std::vector<std::uint8_t>& bgra_premult,
                             TransferFunction tf = TransferFunction::srgb) {
  auto handle = ctx.cpu_bgra_pool(w, h).acquire();
  auto* storage = yacut::hal::texture_storage_cast<CpuTextureStorage>(handle.data());
  if (storage == nullptr) {
    return {};
  }
  storage->pixels = bgra_premult;
  storage->native_texture = storage->pixels.data();
  storage->color = ColorInfo{ColorPrimaries::bt709, tf, MatrixCoefficients::identity,
                             ColorRange::full, BitDepth::bit8, AlphaMode::premultiplied};
  return FrameRef(std::move(handle));
}

#ifdef __APPLE__
FrameRef make_metal_f16_frame(yacut::platform::apple::MetalRenderer& renderer, std::uint32_t w,
                              std::uint32_t h, const std::vector<std::uint8_t>& bgra_premult) {
  ExternalTexture ext;
  ext.native_handle = bgra_premult.data();
  ext.kind = TextureKind::cpu_buffer;
  ext.format = PixelFormat::bgra8;
  ext.width = w;
  ext.height = h;
  ext.color = ColorInfo{ColorPrimaries::bt709, TransferFunction::srgb,
                        MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8,
                        AlphaMode::premultiplied};
  auto imp = renderer.context().import_texture(ext);
  if (!imp) {
    return {};
  }
  ColorConvertRequest creq;
  creq.input = imp.value().frame;
  creq.output_width = w;
  creq.output_height = h;
  creq.output_format = PixelFormat::rgba16f;
  creq.output_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::linear,
                                MatrixCoefficients::identity, ColorRange::full, BitDepth::float16,
                                AlphaMode::premultiplied};
  auto conv = sync_wait(renderer.render(creq, VideoToken{}));
  return conv ? conv.value().frame : FrameRef{};
}

std::vector<std::uint8_t> readback_metal_working_bgra(
    yacut::platform::apple::MetalRenderer& renderer, const FrameRef& frame, std::uint32_t w,
    std::uint32_t h, TransferFunction dst_tf = TransferFunction::sdr) {
  std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * 4U, 0);
  ReadbackTarget rb{out.data(), static_cast<std::size_t>(w) * 4U, w, h, PixelFormat::bgra8,
                    nullptr,    0,
                    ColorInfo{ColorPrimaries::bt709, dst_tf,
                              MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8,
                              AlphaMode::straight}};
  rb.unpremultiply_alpha = true;
  const auto st = renderer.context().readback(frame, rb);
  if (!st.ok()) {
    return {};
  }
  // Re-premultiply in dst_tf to match CPU renderer's BGRA8 premultiplied convention.
  for (std::size_t i = 0; i < out.size(); i += 4U) {
    const float a = static_cast<float>(out[i + 3U]) * (1.0F / 255.0F);
    out[i + 0U] = static_cast<std::uint8_t>(std::lround(static_cast<float>(out[i + 0U]) * a));
    out[i + 1U] = static_cast<std::uint8_t>(std::lround(static_cast<float>(out[i + 1U]) * a));
    out[i + 2U] = static_cast<std::uint8_t>(std::lround(static_cast<float>(out[i + 2U]) * a));
  }
  return out;
}
#endif

}  // namespace

TEST(ColorGrade, BakeLookCubeLutAccuracyAcrossSpaces) {
  const auto raw_id = parse_cube_lut_text(make_identity_cube_text(17U));
  ASSERT_TRUE(raw_id.has_value());

  // 1. sRGB identity round-trip.
  {
    const BakedColorLut3D baked =
        bake_look_cube_lut(raw_id.value(), LookLutSpace::srgb, ColorPrimaries::bt709);
    ASSERT_TRUE(baked.valid());
    EXPECT_EQ(baked.edge_size, 17U);
    EXPECT_EQ(baked.shaper, ColorShaperMode::none);
    const std::array<float, 3> lin_in{0.18F, 0.42F, 0.75F};
    const auto lin_out = evaluate_look_lut(baked, LookLutSpace::srgb, lin_in[0], lin_in[1], lin_in[2]);
    for (std::size_t c = 0; c < 3U; ++c) {
      EXPECT_NEAR(lin_out[c], lin_in[c], 2e-3F);
    }
  }

  // 2. BT.709 identity round-trip.
  {
    const BakedColorLut3D baked =
        bake_look_cube_lut(raw_id.value(), LookLutSpace::bt709, ColorPrimaries::bt709);
    ASSERT_TRUE(baked.valid());
    const std::array<float, 3> lin_in{0.12F, 0.50F, 0.85F};
    const auto lin_out =
        evaluate_look_lut(baked, LookLutSpace::bt709, lin_in[0], lin_in[1], lin_in[2]);
    for (std::size_t c = 0; c < 3U; ++c) {
      EXPECT_NEAR(lin_out[c], lin_in[c], 2e-3F);
    }
  }

  // 3. ACEScct identity round-trip (including HDR > 1.0!).
  {
    const auto raw_id33 = parse_cube_lut_text(make_identity_cube_text(33U));
    ASSERT_TRUE(raw_id33.has_value());
    const BakedColorLut3D baked =
        bake_look_cube_lut(raw_id33.value(), LookLutSpace::acescct, ColorPrimaries::bt709);
    ASSERT_TRUE(baked.valid());
    EXPECT_EQ(baked.shaper, ColorShaperMode::acescct);
    const std::array<float, 3> lin_in{0.18F, 1.0F, 4.0F};
    const auto lin_out =
        evaluate_look_lut(baked, LookLutSpace::acescct, lin_in[0], lin_in[1], lin_in[2]);
    EXPECT_NEAR(lin_out[0], lin_in[0], 5e-3F);
    EXPECT_NEAR(lin_out[1], lin_in[1], 2e-2F);
    EXPECT_NEAR(lin_out[2], lin_in[2], 8e-2F);
  }

  // 4. Linear identity round-trip (exact).
  {
    const BakedColorLut3D baked =
        bake_look_cube_lut(raw_id.value(), LookLutSpace::linear, ColorPrimaries::bt709);
    ASSERT_TRUE(baked.valid());
    const std::array<float, 3> lin_in{0.25F, 0.50F, 0.75F};
    const auto lin_out =
        evaluate_look_lut(baked, LookLutSpace::linear, lin_in[0], lin_in[1], lin_in[2]);
    for (std::size_t c = 0; c < 3U; ++c) {
      EXPECT_NEAR(lin_out[c], lin_in[c], 1e-5F);
    }
  }

  // 5. Non-identity sRGB Look LUT pre-baking matches manual decode.
  {
    const auto raw_warm = parse_cube_lut_text(make_warm_shift_cube_text(17U));
    ASSERT_TRUE(raw_warm.has_value());
    const BakedColorLut3D baked =
        bake_look_cube_lut(raw_warm.value(), LookLutSpace::srgb, ColorPrimaries::bt709);
    const float lin_mid = yacut::core::color_math::srgb_to_linear(0.5F);
    const auto out = evaluate_look_lut(baked, LookLutSpace::srgb, lin_mid, lin_mid, lin_mid);
    EXPECT_NEAR(out[0], yacut::core::color_math::srgb_to_linear(0.5F * 1.15F), 2e-3F);
    EXPECT_NEAR(out[1], yacut::core::color_math::srgb_to_linear(0.5F * 0.98F), 2e-3F);
    EXPECT_NEAR(out[2], yacut::core::color_math::srgb_to_linear(0.5F * 0.80F), 2e-3F);
  }
}

TEST(ColorGrade, DraftJsonRoundTripAndStrictValidation) {
  const std::string valid_json = R"JSON({
    "version": 1,
    "canvas": { "width": 1280, "height": 720 },
    "assets": {
      "v1": { "path": "media/a.mp4" },
      "lut_match": { "path": "work/b_to_a.cube" }
    },
    "tracks": [
      {
        "id": "t_vid",
        "kind": "video",
        "clips": [
          {
            "id": "c1",
            "type": "video",
            "asset": "v1",
            "timeline": { "start": 0, "end": 3000 },
            "source": { "in": 0 },
            "effects": [
              { "id": "fx_grade", "builtin": "color_grade", "lut": "lut_match" }
            ]
          }
        ]
      },
      {
        "id": "t_adj",
        "kind": "video",
        "adjustment": true,
        "effects": [
          { "id": "fx_adj_grade", "builtin": "color_grade" }
        ],
        "clips": []
      }
    ],
    "params": {
      "effects": {
        "fx_grade": {
          "args": {
            "wb_gain": [1.1, 1.0, 0.9],
            "in_black": 0.02,
            "in_white": 0.98,
            "gamma": 1.15,
            "out_black": 0.01,
            "out_white": 0.99,
            "lut_space": "srgb",
            "lut_intensity": 0.8,
            "intensity": 0.9
          }
        }
      }
    }
  })JSON";

  ValidationOptions vopts;
  const ValidationReport rep = validate_draft_json(valid_json, vopts);
  EXPECT_TRUE(rep.ok());
  EXPECT_FALSE(has_issue_code(rep, "UNKNOWN_EFFECT_ASSET"));

  auto parsed = parse_draft(valid_json);
  ASSERT_TRUE(parsed.has_value());
  ASSERT_EQ(parsed.value().document.topology->tracks.size(), 2U);
  const auto& clip_fx = parsed.value().document.topology->tracks[0].clips[0].effects[0];
  EXPECT_EQ(clip_fx.id, "fx_grade");
  EXPECT_EQ(clip_fx.builtin, "color_grade");
  EXPECT_EQ(clip_fx.lut_asset, "lut_match");
  EXPECT_TRUE(clip_fx.asset_id.empty());

  const auto& track_fx = parsed.value().document.topology->tracks[1].effects[0];
  EXPECT_EQ(track_fx.id, "fx_adj_grade");
  EXPECT_EQ(track_fx.builtin, "color_grade");
  EXPECT_TRUE(track_fx.lut_asset.empty());

  // Round-trip serialize -> re-parse.
  const std::string serialized = serialize_draft(parsed.value().document);
  auto reparsed = parse_draft(serialized);
  ASSERT_TRUE(reparsed.has_value());
  EXPECT_EQ(reparsed.value().document.topology->tracks[0].clips[0].effects[0], clip_fx);
  EXPECT_EQ(reparsed.value().document.topology->tracks[1].effects[0], track_fx);

  // Invalid 1: unknown builtin.
  {
    const std::string bad = R"JSON({
      "version": 1,
      "canvas": { "width": 1280, "height": 720 },
      "assets": { "v1": { "path": "media/a.mp4" } },
      "tracks": [{
        "id": "t1", "kind": "video",
        "clips": [{
          "id": "c1", "type": "video", "asset": "v1",
          "timeline": { "start": 0, "end": 1000 }, "source": { "in": 0 },
          "effects": [{ "id": "fx1", "builtin": "unknown_fx" }]
        }]
      }]
    })JSON";
    const ValidationReport r = validate_draft_json(bad, vopts);
    EXPECT_TRUE(has_issue_code(r, "UNKNOWN_BUILTIN_EFFECT"));
  }

  // Invalid 2: both asset and builtin specified.
  {
    const std::string bad = R"JSON({
      "version": 1,
      "canvas": { "width": 1280, "height": 720 },
      "assets": {
        "v1": { "path": "media/a.mp4" },
        "pkg": { "path": "fx/a.yafx" }
      },
      "tracks": [{
        "id": "t1", "kind": "video",
        "clips": [{
          "id": "c1", "type": "video", "asset": "v1",
          "timeline": { "start": 0, "end": 1000 }, "source": { "in": 0 },
          "effects": [{ "id": "fx1", "asset": "pkg", "builtin": "color_grade" }]
        }]
      }]
    })JSON";
    const ValidationReport r = validate_draft_json(bad, vopts);
    EXPECT_TRUE(has_issue_code(r, "INVALID_EFFECT_ENTRY"));
  }

  // Invalid 3: unknown lut asset & non-.cube lut asset.
  {
    const std::string bad = R"JSON({
      "version": 1,
      "canvas": { "width": 1280, "height": 720 },
      "assets": {
        "v1": { "path": "media/a.mp4" },
        "not_cube": { "path": "media/photo.png" }
      },
      "tracks": [{
        "id": "t1", "kind": "video",
        "clips": [{
          "id": "c1", "type": "video", "asset": "v1",
          "timeline": { "start": 0, "end": 1000 }, "source": { "in": 0 },
          "effects": [
            { "id": "fx1", "builtin": "color_grade", "lut": "missing_lut" },
            { "id": "fx2", "builtin": "color_grade", "lut": "not_cube" }
          ]
        }]
      }]
    })JSON";
    const ValidationReport r = validate_draft_json(bad, vopts);
    EXPECT_TRUE(has_issue_code(r, "UNKNOWN_LUT_ASSET"));
    EXPECT_TRUE(has_issue_code(r, "INVALID_LUT_ASSET"));
  }

  // Invalid 4: unknown arg & invalid lut_space enum.
  {
    const std::string bad = R"JSON({
      "version": 1,
      "canvas": { "width": 1280, "height": 720 },
      "assets": { "v1": { "path": "media/a.mp4" } },
      "tracks": [{
        "id": "t1", "kind": "video",
        "clips": [{
          "id": "c1", "type": "video", "asset": "v1",
          "timeline": { "start": 0, "end": 1000 }, "source": { "in": 0 },
          "effects": [{ "id": "fx1", "builtin": "color_grade" }]
        }]
      }],
      "params": {
        "effects": {
          "fx1": {
            "args": {
              "bogus_param": 1.0,
              "lut_space": "invalid_space"
            }
          }
        }
      }
    })JSON";
    const ValidationReport r = validate_draft_json(bad, vopts);
    EXPECT_TRUE(has_issue_code(r, "UNKNOWN_EFFECT_ARG"));
    EXPECT_TRUE(has_issue_code(r, "INVALID_PARAM_VALUE"));
  }
}

TEST(ColorGrade, PassthroughShortCircuitSkipsPass) {
  EditorRuntime runtime;
  DesktopCpuRenderer renderer;
  OpContext ctx(runtime, renderer, {});

  const std::vector<std::uint8_t> pixels(std::size_t{4} * 4U * 4U, 180U);
  const FrameRef input = make_cpu_bgra_frame(ctx, 4U, 4U, pixels);
  ASSERT_TRUE(input.valid());

  // 1. All-default identity args -> zero pass, exact same FrameRef payload pointer.
  {
    EffectOp op;
    op.kind = "builtin";
    op.builtin_name = "color_grade";
    EvaluatedInput in{ExecStatus::ok, yacut::core::ExecError::none, input};
    const NodeOutputs out = sync_wait(eval_effect(ctx, op, std::span(&in, 1U), VideoToken{}));
    ASSERT_EQ(out.status, ExecStatus::ok);
    ASSERT_EQ(out.ports.size(), 1U);
    EXPECT_EQ(out.ports[0].as<GpuTexture>(), input.as<GpuTexture>());
  }

  // 2. Non-identity WB + Levels, but intensity == 0 -> zero pass.
  {
    EffectOp op;
    op.kind = "builtin";
    op.builtin_name = "color_grade";
    op.evaluated_args = {
        NamedEvaluatedParam{"wb_gain", Vec3{1.4, 0.9, 0.7}},
        NamedEvaluatedParam{"gamma", 1.3},
        NamedEvaluatedParam{"intensity", 0.0},
    };
    EvaluatedInput in{ExecStatus::ok, yacut::core::ExecError::none, input};
    const NodeOutputs out = sync_wait(eval_effect(ctx, op, std::span(&in, 1U), VideoToken{}));
    ASSERT_EQ(out.status, ExecStatus::ok);
    EXPECT_EQ(out.ports[0].as<GpuTexture>(), input.as<GpuTexture>());
  }

  ctx.shutdown();
}

TEST(ColorGrade, CpuAndMetalParityForWbLevelsShotMatchLutAndCombined) {
  constexpr std::uint32_t kW = 8U;
  constexpr std::uint32_t kH = 8U;

  // Generate a Shot-Match .cube LUT via fit_shot_match_cube_lut (cool src -> warm ref).
  std::vector<std::uint8_t> src_ref_buf(static_cast<std::size_t>(kW) * kH * 4U);
  std::vector<std::uint8_t> dst_ref_buf(static_cast<std::size_t>(kW) * kH * 4U);
  const std::size_t num_pixels = static_cast<std::size_t>(kW) * kH;
  for (std::size_t i = 0; i < num_pixels; ++i) {
    src_ref_buf[i * 4U + 0U] = 170;  // B
    src_ref_buf[i * 4U + 1U] = 130;  // G
    src_ref_buf[i * 4U + 2U] = 100;  // R
    src_ref_buf[i * 4U + 3U] = 255;

    dst_ref_buf[i * 4U + 0U] = 105;  // B
    dst_ref_buf[i * 4U + 1U] = 140;  // G
    dst_ref_buf[i * 4U + 2U] = 185;  // R
    dst_ref_buf[i * 4U + 3U] = 255;
  }
  const yacut::core::ColorFrameView src_view{src_ref_buf.data(), kW, kH, kW * 4U, 0};
  const yacut::core::ColorFrameView ref_view{dst_ref_buf.data(), kW, kH, kW * 4U, 0};
  yacut::core::ShotMatchOptions sm_opts;
  sm_opts.lut_size = 17U;
  sm_opts.strength = 1.0F;
  auto match_res = fit_shot_match_cube_lut(std::span(&src_view, 1U), std::span(&ref_view, 1U),
                                           sm_opts);
  ASSERT_TRUE(match_res.has_value());

  const auto tmp_lut_path =
      std::filesystem::temp_directory_path() / "yacut_test_color_grade_shot_match.cube";
  {
    std::ofstream ofs(tmp_lut_path, std::ios::binary);
    ASSERT_TRUE(ofs.is_open());
    ofs << match_res.value().cube_text;
  }

  // Test image: varied RGB + semi-transparent pixel to test unpremultiply/re-premultiply.
  std::vector<std::uint8_t> img(static_cast<std::size_t>(kW) * kH * 4U);
  for (std::uint32_t y = 0; y < kH; ++y) {
    for (std::uint32_t x = 0; x < kW; ++x) {
      const std::size_t off = (static_cast<std::size_t>(y) * kW + x) * 4U;
      const std::uint8_t a = (y < kH / 2U) ? 255U : 160U;
      const float af = static_cast<float>(a) / 255.0F;
      const float r = 0.25F + 0.50F * (static_cast<float>(x) / static_cast<float>(kW - 1U));
      const float g = 0.30F + 0.40F * (static_cast<float>(y) / static_cast<float>(kH - 1U));
      const float b = 0.45F;
      img[off + 0U] = static_cast<std::uint8_t>(std::lround(b * af * 255.0F));
      img[off + 1U] = static_cast<std::uint8_t>(std::lround(g * af * 255.0F));
      img[off + 2U] = static_cast<std::uint8_t>(std::lround(r * af * 255.0F));
      img[off + 3U] = a;
    }
  }

  EditorRuntime cpu_runtime;
  DesktopCpuRenderer cpu_renderer;
  OpContext cpu_ctx(cpu_runtime, cpu_renderer, {});
  constexpr yacut::core::AssetId kLutAssetId = 42U;
  cpu_ctx.assets.emplace(kLutAssetId, AssetEntry{tmp_lut_path.string()});
  const FrameRef cpu_in = make_cpu_bgra_frame(cpu_ctx, kW, kH, img, TransferFunction::srgb);
  ASSERT_TRUE(cpu_in.valid());

#ifdef __APPLE__
  EditorRuntime metal_runtime;
  yacut::platform::apple::MetalRenderer metal_renderer;
  const bool has_metal = metal_renderer.valid();
  ASSERT_TRUE(has_metal);
  std::unique_ptr<OpContext> metal_ctx;
  FrameRef metal_in;
  if (has_metal) {
    metal_ctx = std::make_unique<OpContext>(
        metal_runtime, metal_renderer, yacut::pipeline::ClipSessionManagerConfig{});
    metal_ctx->assets.emplace(kLutAssetId, AssetEntry{tmp_lut_path.string()});
    metal_in = make_metal_f16_frame(metal_renderer, kW, kH, img);
    ASSERT_TRUE(metal_in.valid());
  }
#endif

  auto run_and_compare = [&](const EffectOp& op, int max_channel_diff) {
    EvaluatedInput cin{ExecStatus::ok, yacut::core::ExecError::none, cpu_in};
    const NodeOutputs cout = sync_wait(eval_effect(cpu_ctx, op, std::span(&cin, 1U), VideoToken{}));
    ASSERT_EQ(cout.status, ExecStatus::ok);
    ASSERT_EQ(cout.ports.size(), 1U);
    EXPECT_NE(cout.ports[0].as<GpuTexture>(), cpu_in.as<GpuTexture>());
    const auto* ctex = cout.ports[0].as<GpuTexture>();
    ASSERT_TRUE(ctex != nullptr);
    const auto* cbytes = static_cast<const std::uint8_t*>(ctex->native_texture);
    ASSERT_TRUE(cbytes != nullptr);

    // Ensure grading actually changed the image relative to input.
    int total_delta = 0;
    for (std::size_t i = 0; i < img.size(); ++i) {
      total_delta += std::abs(static_cast<int>(cbytes[i]) - static_cast<int>(img[i]));
    }
    EXPECT_TRUE(total_delta > 100);

#ifdef __APPLE__
    if (has_metal) {
      EvaluatedInput minp{ExecStatus::ok, yacut::core::ExecError::none, metal_in};
      const NodeOutputs mout =
          sync_wait(eval_effect(*metal_ctx, op, std::span(&minp, 1U), VideoToken{}));
      ASSERT_EQ(mout.status, ExecStatus::ok);
      ASSERT_EQ(mout.ports.size(), 1U);
      EXPECT_NE(mout.ports[0].as<GpuTexture>(), metal_in.as<GpuTexture>());
      const std::vector<std::uint8_t> mbytes =
          readback_metal_working_bgra(metal_renderer, mout.ports[0], kW, kH);
      ASSERT_EQ(mbytes.size(), img.size());
      int max_diff = 0;
      for (std::size_t i = 0; i < img.size(); ++i) {
        max_diff = std::max(max_diff, std::abs(static_cast<int>(cbytes[i]) -
                                               static_cast<int>(mbytes[i])));
      }
      EXPECT_TRUE(max_diff <= max_channel_diff);
    }
#else
    (void)max_channel_diff;
#endif
  };

  // Case A: WB-only.
  {
    EffectOp op;
    op.kind = "builtin";
    op.builtin_name = "color_grade";
    op.evaluated_args = {
        NamedEvaluatedParam{"wb_gain", Vec3{1.25, 0.95, 0.75}},
    };
    run_and_compare(op, 2);
  }

  // Case B: Levels-only.
  {
    EffectOp op;
    op.kind = "builtin";
    op.builtin_name = "color_grade";
    op.evaluated_args = {
        NamedEvaluatedParam{"in_black", 0.05},
        NamedEvaluatedParam{"in_white", 0.92},
        NamedEvaluatedParam{"gamma", 1.25},
        NamedEvaluatedParam{"out_black", 0.02},
        NamedEvaluatedParam{"out_white", 0.96},
    };
    run_and_compare(op, 2);
  }

  // Case C: Look-LUT-only (shot match .cube).
  {
    EffectOp op;
    op.kind = "builtin";
    op.builtin_name = "color_grade";
    op.lut_asset_id = kLutAssetId;
    op.evaluated_args = {
        NamedEvaluatedParam{"lut_space", std::string("srgb")},
        NamedEvaluatedParam{"lut_intensity", 1.0},
    };
    run_and_compare(op, 3);
  }

  // Case D: All 3 combined in 1 single pass.
  {
    EffectOp op;
    op.kind = "builtin";
    op.builtin_name = "color_grade";
    op.lut_asset_id = kLutAssetId;
    op.evaluated_args = {
        NamedEvaluatedParam{"wb_gain", Vec3{1.15, 0.98, 0.85}},
        NamedEvaluatedParam{"in_black", 0.03},
        NamedEvaluatedParam{"in_white", 0.95},
        NamedEvaluatedParam{"gamma", 1.15},
        NamedEvaluatedParam{"out_black", 0.01},
        NamedEvaluatedParam{"out_white", 0.98},
        NamedEvaluatedParam{"lut_space", std::string("srgb")},
        NamedEvaluatedParam{"lut_intensity", 0.75},
        NamedEvaluatedParam{"intensity", 0.85},
    };
    run_and_compare(op, 3);
  }

#ifdef __APPLE__
  if (metal_ctx) {
    metal_ctx->shutdown();
  }
#endif
  cpu_ctx.shutdown();
  std::error_code ec;
  std::filesystem::remove(tmp_lut_path, ec);
}

#ifdef __APPLE__
TEST(ColorGrade, ChainedAfterChromaKeyYafxOnMetal) {
  yacut::platform::apple::MetalRenderer renderer;
  ASSERT_TRUE(renderer.valid());

  const std::filesystem::path chroma_path =
      std::filesystem::path(YACUT_SOURCE_DIR) / "assets" / "effects" / "builtin" /
      "chroma_key.yafx";
  if (!std::filesystem::exists(chroma_path)) {
    return;
  }

  EditorRuntime runtime;
  OpContext ctx(runtime, renderer, {});
  ctx.effect_packages = std::make_shared<yacut::effect::EffectPackageRegistry>();
  ctx.effect_evaluator = std::make_shared<yacut::effect::LuaEffectParamEvaluator>();
  constexpr yacut::core::AssetId kChromaAssetId = 101U;
  ctx.assets.emplace(kChromaAssetId, AssetEntry{chroma_path.string()});

  // Left half: pure green screen (B=0, G=255, R=0); Right half: warm skin/orange (B=80, G=130, R=200).
  constexpr std::uint32_t kW = 16U;
  constexpr std::uint32_t kH = 16U;
  std::vector<std::uint8_t> img(static_cast<std::size_t>(kW) * kH * 4U);
  for (std::uint32_t y = 0; y < kH; ++y) {
    for (std::uint32_t x = 0; x < kW; ++x) {
      const std::size_t off = (static_cast<std::size_t>(y) * kW + x) * 4U;
      if (x < kW / 2U) {
        img[off + 0U] = 0;
        img[off + 1U] = 255;
        img[off + 2U] = 0;
        img[off + 3U] = 255;
      } else {
        img[off + 0U] = 80;
        img[off + 1U] = 130;
        img[off + 2U] = 200;
        img[off + 3U] = 255;
      }
    }
  }

  const FrameRef in_frame = make_metal_f16_frame(renderer, kW, kH, img);
  ASSERT_TRUE(in_frame.valid());

  // Pass 1: chroma_key.yafx
  EffectOp ck_op;
  ck_op.kind = "yafx";
  ck_op.package_asset_id = kChromaAssetId;
  EvaluatedInput ck_in{ExecStatus::ok, yacut::core::ExecError::none, in_frame};
  const NodeOutputs ck_out = sync_wait(eval_effect(ctx, ck_op, std::span(&ck_in, 1U), VideoToken{}));
  ASSERT_EQ(ck_out.status, ExecStatus::ok);
  ASSERT_EQ(ck_out.ports.size(), 1U);

  // Pass 2: builtin color_grade chained directly after chroma_key
  EffectOp cg_op;
  cg_op.kind = "builtin";
  cg_op.builtin_name = "color_grade";
  cg_op.evaluated_args = {
      NamedEvaluatedParam{"wb_gain", Vec3{1.2, 1.0, 0.7}},
      NamedEvaluatedParam{"gamma", 1.1},
  };
  EvaluatedInput cg_in{ExecStatus::ok, yacut::core::ExecError::none, ck_out.ports[0]};
  const NodeOutputs cg_out = sync_wait(eval_effect(ctx, cg_op, std::span(&cg_in, 1U), VideoToken{}));
  ASSERT_EQ(cg_out.status, ExecStatus::ok);
  ASSERT_EQ(cg_out.ports.size(), 1U);

  const std::vector<std::uint8_t> ck_bytes =
      readback_metal_working_bgra(renderer, ck_out.ports[0], kW, kH, TransferFunction::srgb);
  const std::vector<std::uint8_t> cg_bytes =
      readback_metal_working_bgra(renderer, cg_out.ports[0], kW, kH, TransferFunction::srgb);
  ASSERT_EQ(ck_bytes.size(), img.size());
  ASSERT_EQ(cg_bytes.size(), img.size());

  // Green screen pixel (x=2, y=8) must stay transparent after color_grade.
  const std::size_t green_off = (std::size_t{8} * kW + 2U) * 4U;
  EXPECT_TRUE(ck_bytes[green_off + 3U] <= 5U);
  EXPECT_TRUE(cg_bytes[green_off + 3U] <= 5U);
  EXPECT_TRUE(cg_bytes[green_off + 0U] <= 5U);
  EXPECT_TRUE(cg_bytes[green_off + 1U] <= 5U);
  EXPECT_TRUE(cg_bytes[green_off + 2U] <= 5U);

  // Subject pixel (x=12, y=8) must remain opaque and have R boosted & B reduced by wb_gain.
  const std::size_t subj_off = (std::size_t{8} * kW + 12U) * 4U;
  EXPECT_TRUE(cg_bytes[subj_off + 3U] >= 250U);
  EXPECT_TRUE(cg_bytes[subj_off + 2U] > ck_bytes[subj_off + 2U]);
  EXPECT_TRUE(cg_bytes[subj_off + 0U] < ck_bytes[subj_off + 0U]);

  ctx.shutdown();
}
#endif
