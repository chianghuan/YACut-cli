// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/draft/draft_loader.hpp"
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

using yacut::core::ColorPrimaries;
using yacut::core::EffectOp;
using yacut::core::EvaluatedInput;
using yacut::core::ExecStatus;
using yacut::core::FrameRef;
using yacut::core::NamedEvaluatedParam;
using yacut::core::NodeOutputs;
using yacut::core::Vec3;
using yacut::core::VideoToken;
using yacut::core::sync_wait;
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

double compute_luma_stddev_bgra(const std::uint8_t* bgra, std::size_t pixel_count) {
  double sum = 0.0;
  double sum_sq = 0.0;
  for (std::size_t i = 0; i < pixel_count; ++i) {
    const double b = static_cast<double>(bgra[i * 4U + 0U]);
    const double g = static_cast<double>(bgra[i * 4U + 1U]);
    const double r = static_cast<double>(bgra[i * 4U + 2U]);
    const double y = 0.2126 * r + 0.7152 * g + 0.0722 * b;
    sum += y;
    sum_sq += y * y;
  }
  const double mean = sum / static_cast<double>(pixel_count);
  const double var = std::max(sum_sq / static_cast<double>(pixel_count) - mean * mean, 0.0);
  return std::sqrt(var);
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
                    ColorInfo{ColorPrimaries::bt709, dst_tf, MatrixCoefficients::identity,
                              ColorRange::full, BitDepth::bit8, AlphaMode::straight}};
  rb.unpremultiply_alpha = true;
  const auto st = renderer.context().readback(frame, rb);
  if (!st.ok()) {
    return {};
  }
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

TEST(Clahe, DraftJsonRoundTripAndStrictValidation) {
  const std::string valid_json = R"JSON({
    "version": 1,
    "canvas": { "width": 1280, "height": 720 },
    "assets": {
      "v1": { "path": "media/a.mp4" }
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
              { "id": "fx_clahe", "builtin": "clahe" }
            ]
          }
        ]
      },
      {
        "id": "t_adj",
        "kind": "video",
        "adjustment": true,
        "effects": [
          { "id": "fx_adj_clahe", "builtin": "clahe" }
        ],
        "clips": []
      }
    ],
    "params": {
      "effects": {
        "fx_clahe": {
          "args": {
            "clip_limit": 2.5,
            "tiles_x": 8,
            "tiles_y": 6,
            "strength": 0.65,
            "global_blend": 0.3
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
  EXPECT_EQ(clip_fx.id, "fx_clahe");
  EXPECT_EQ(clip_fx.builtin, "clahe");
  EXPECT_TRUE(clip_fx.asset_id.empty());
  EXPECT_TRUE(clip_fx.lut_asset.empty());

  const auto& track_fx = parsed.value().document.topology->tracks[1].effects[0];
  EXPECT_EQ(track_fx.id, "fx_adj_clahe");
  EXPECT_EQ(track_fx.builtin, "clahe");

  const std::string serialized = serialize_draft(parsed.value().document);
  auto reparsed = parse_draft(serialized);
  ASSERT_TRUE(reparsed.has_value());
  EXPECT_EQ(reparsed.value().document.topology->tracks[0].clips[0].effects[0], clip_fx);
  EXPECT_EQ(reparsed.value().document.topology->tracks[1].effects[0], track_fx);

  // Invalid 1: unknown arg rejected with UNKNOWN_EFFECT_ARG.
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
          "effects": [{ "id": "fx1", "builtin": "clahe" }]
        }]
      }],
      "params": {
        "effects": {
          "fx1": {
            "args": {
              "clip_limit": 2.0,
              "bogus_param": 0.5
            }
          }
        }
      }
    })JSON";
    const ValidationReport r = validate_draft_json(bad, vopts);
    EXPECT_FALSE(r.ok());
    EXPECT_TRUE(has_issue_code(r, "UNKNOWN_EFFECT_ARG"));
  }

  // Invalid 2: clahe with lut rejected with INVALID_EFFECT_ENTRY.
  {
    const std::string bad = R"JSON({
      "version": 1,
      "canvas": { "width": 1280, "height": 720 },
      "assets": {
        "v1": { "path": "media/a.mp4" },
        "lut1": { "path": "work/look.cube" }
      },
      "tracks": [{
        "id": "t1", "kind": "video",
        "clips": [{
          "id": "c1", "type": "video", "asset": "v1",
          "timeline": { "start": 0, "end": 1000 }, "source": { "in": 0 },
          "effects": [{ "id": "fx1", "builtin": "clahe", "lut": "lut1" }]
        }]
      }]
    })JSON";
    const ValidationReport r = validate_draft_json(bad, vopts);
    EXPECT_FALSE(r.ok());
    EXPECT_TRUE(has_issue_code(r, "INVALID_EFFECT_ENTRY"));
  }
}

TEST(Clahe, StrengthZeroShortCircuitsWithZeroPasses) {
  EditorRuntime runtime;
  DesktopCpuRenderer renderer;
  OpContext ctx(runtime, renderer, {});

  const std::vector<std::uint8_t> pixels(std::size_t{16} * 16U * 4U, 140U);
  const FrameRef input = make_cpu_bgra_frame(ctx, 16U, 16U, pixels);
  ASSERT_TRUE(input.valid());

  EffectOp op;
  op.kind = "builtin";
  op.builtin_name = "clahe";
  op.evaluated_args = {
      NamedEvaluatedParam{"clip_limit", 4.0},
      NamedEvaluatedParam{"strength", 0.0},
  };
  EvaluatedInput in{ExecStatus::ok, yacut::core::ExecError::none, input};
  const NodeOutputs out = sync_wait(eval_effect(ctx, op, std::span(&in, 1U), VideoToken{}));
  ASSERT_EQ(out.status, ExecStatus::ok);
  ASSERT_EQ(out.ports.size(), 1U);
  EXPECT_EQ(out.ports[0].as<GpuTexture>(), input.as<GpuTexture>());

  ctx.shutdown();
}

TEST(Clahe, HazySyntheticFrameGainsLocalContrastAndPreservesNeutralGrayHue) {
  constexpr std::uint32_t kW = 64U;
  constexpr std::uint32_t kH = 64U;
  std::vector<std::uint8_t> hazy(static_cast<std::size_t>(kW) * kH * 4U);

  // Neutral gray hazy pattern compressed into [110, 146] (low local contrast).
  for (std::uint32_t y = 0; y < kH; ++y) {
    for (std::uint32_t x = 0; x < kW; ++x) {
      const bool checker = (((x / 8U) + (y / 8U)) % 2U) == 0U;
      const std::uint8_t v =
          checker ? static_cast<std::uint8_t>(112U + (x % 8U))
                  : static_cast<std::uint8_t>(138U + (y % 8U));
      const std::size_t off = (static_cast<std::size_t>(y) * kW + x) * 4U;
      hazy[off + 0U] = v;
      hazy[off + 1U] = v;
      hazy[off + 2U] = v;
      hazy[off + 3U] = 255U;
    }
  }

  EditorRuntime runtime;
  DesktopCpuRenderer renderer;
  OpContext ctx(runtime, renderer, {});
  const FrameRef input = make_cpu_bgra_frame(ctx, kW, kH, hazy, TransferFunction::srgb);
  ASSERT_TRUE(input.valid());

  EffectOp op;
  op.kind = "builtin";
  op.builtin_name = "clahe";
  op.evaluated_args = {
      NamedEvaluatedParam{"clip_limit", 3.0},
      NamedEvaluatedParam{"tiles_x", std::int64_t{4}},
      NamedEvaluatedParam{"tiles_y", std::int64_t{4}},
      NamedEvaluatedParam{"strength", 0.8},
      NamedEvaluatedParam{"global_blend", 0.2},
  };
  EvaluatedInput in{ExecStatus::ok, yacut::core::ExecError::none, input};
  const NodeOutputs out = sync_wait(eval_effect(ctx, op, std::span(&in, 1U), VideoToken{}));
  ASSERT_EQ(out.status, ExecStatus::ok);
  ASSERT_EQ(out.ports.size(), 1U);
  const auto* otex = out.ports[0].as<GpuTexture>();
  ASSERT_TRUE(otex != nullptr);
  const auto* obytes = static_cast<const std::uint8_t*>(otex->native_texture);
  ASSERT_TRUE(obytes != nullptr);

  const double in_std = compute_luma_stddev_bgra(hazy.data(), static_cast<std::size_t>(kW) * kH);
  const double out_std = compute_luma_stddev_bgra(obytes, static_cast<std::size_t>(kW) * kH);
  EXPECT_TRUE(out_std > in_std * 1.4);

  // Neutral gray input must remain neutral gray (R == G == B within 1 LSB).
  for (std::size_t i = 0; i < static_cast<std::size_t>(kW) * kH; ++i) {
    const int b = obytes[i * 4U + 0U];
    const int g = obytes[i * 4U + 1U];
    const int r = obytes[i * 4U + 2U];
    EXPECT_TRUE(std::abs(r - g) <= 1);
    EXPECT_TRUE(std::abs(g - b) <= 1);
    EXPECT_TRUE(std::abs(r - b) <= 1);
  }

  ctx.shutdown();
}

TEST(Clahe, CpuAndMetalParity) {
  constexpr std::uint32_t kW = 64U;
  constexpr std::uint32_t kH = 48U;
  std::vector<std::uint8_t> img(static_cast<std::size_t>(kW) * kH * 4U);

  for (std::uint32_t y = 0; y < kH; ++y) {
    for (std::uint32_t x = 0; x < kW; ++x) {
      const std::size_t off = (static_cast<std::size_t>(y) * kW + x) * 4U;
      const std::uint8_t a = (y < (kH * 3U) / 4U) ? 255U : 180U;
      const float af = static_cast<float>(a) / 255.0F;
      const float u = static_cast<float>(x) / static_cast<float>(kW - 1U);
      const float v = static_cast<float>(y) / static_cast<float>(kH - 1U);
      const float r = 0.30F + 0.25F * u + 0.08F * std::sin(u * 12.0F);
      const float g = 0.32F + 0.20F * v + 0.06F * std::cos(v * 10.0F);
      const float b = 0.38F + 0.18F * (u * v);
      img[off + 0U] = static_cast<std::uint8_t>(std::lround(b * af * 255.0F));
      img[off + 1U] = static_cast<std::uint8_t>(std::lround(g * af * 255.0F));
      img[off + 2U] = static_cast<std::uint8_t>(std::lround(r * af * 255.0F));
      img[off + 3U] = a;
    }
  }

  EditorRuntime cpu_runtime;
  DesktopCpuRenderer cpu_renderer;
  OpContext cpu_ctx(cpu_runtime, cpu_renderer, {});
  const FrameRef cpu_in = make_cpu_bgra_frame(cpu_ctx, kW, kH, img, TransferFunction::srgb);
  ASSERT_TRUE(cpu_in.valid());

#ifdef __APPLE__
  EditorRuntime metal_runtime;
  yacut::platform::apple::MetalRenderer metal_renderer;
  const bool has_metal = metal_renderer.valid();
  ASSERT_TRUE(has_metal);
  OpContext metal_ctx(metal_runtime, metal_renderer, yacut::pipeline::ClipSessionManagerConfig{});
  const FrameRef metal_in = make_metal_f16_frame(metal_renderer, kW, kH, img);
  ASSERT_TRUE(metal_in.valid());
#endif

  EffectOp op;
  op.kind = "builtin";
  op.builtin_name = "clahe";
  op.evaluated_args = {
      NamedEvaluatedParam{"clip_limit", 2.5},
      NamedEvaluatedParam{"tiles_x", std::int64_t{4}},
      NamedEvaluatedParam{"tiles_y", std::int64_t{4}},
      NamedEvaluatedParam{"strength", 0.75},
      NamedEvaluatedParam{"global_blend", 0.25},
  };

  EvaluatedInput cin{ExecStatus::ok, yacut::core::ExecError::none, cpu_in};
  const NodeOutputs cout = sync_wait(eval_effect(cpu_ctx, op, std::span(&cin, 1U), VideoToken{}));
  ASSERT_EQ(cout.status, ExecStatus::ok);
  ASSERT_EQ(cout.ports.size(), 1U);
  const auto* ctex = cout.ports[0].as<GpuTexture>();
  ASSERT_TRUE(ctex != nullptr);
  const auto* cbytes = static_cast<const std::uint8_t*>(ctex->native_texture);
  ASSERT_TRUE(cbytes != nullptr);

#ifdef __APPLE__
  EvaluatedInput minp{ExecStatus::ok, yacut::core::ExecError::none, metal_in};
  const NodeOutputs mout = sync_wait(eval_effect(metal_ctx, op, std::span(&minp, 1U), VideoToken{}));
  ASSERT_EQ(mout.status, ExecStatus::ok);
  ASSERT_EQ(mout.ports.size(), 1U);
  EXPECT_NE(mout.ports[0].as<GpuTexture>(), metal_in.as<GpuTexture>());
  const std::vector<std::uint8_t> mbytes =
      readback_metal_working_bgra(metal_renderer, mout.ports[0], kW, kH);
  ASSERT_EQ(mbytes.size(), img.size());

  int max_diff = 0;
  for (std::size_t i = 0; i < img.size(); ++i) {
    max_diff =
        std::max(max_diff, std::abs(static_cast<int>(cbytes[i]) - static_cast<int>(mbytes[i])));
  }
  EXPECT_TRUE(max_diff <= 3);

  metal_ctx.shutdown();
#endif
  cpu_ctx.shutdown();
}

#ifdef __APPLE__
TEST(Clahe, ChainedChromaKeyClaheColorGradeOnMetal) {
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
  constexpr yacut::core::AssetId kChromaAssetId = 201U;
  ctx.assets.emplace(kChromaAssetId, AssetEntry{chroma_path.string()});

  // Left half: green screen; Right half: hazy low-contrast warm foreground.
  constexpr std::uint32_t kW = 64U;
  constexpr std::uint32_t kH = 32U;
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
        const bool hi = (((x / 4U) + (y / 4U)) % 2U) == 0U;
        img[off + 0U] = hi ? 95U : 115U;
        img[off + 1U] = hi ? 120U : 140U;
        img[off + 2U] = hi ? 150U : 170U;
        img[off + 3U] = 255U;
      }
    }
  }

  const FrameRef in_frame = make_metal_f16_frame(renderer, kW, kH, img);
  ASSERT_TRUE(in_frame.valid());

  // Pass 1: builtin/chroma_key.yafx
  EffectOp ck_op;
  ck_op.kind = "yafx";
  ck_op.package_asset_id = kChromaAssetId;
  EvaluatedInput ck_in{ExecStatus::ok, yacut::core::ExecError::none, in_frame};
  const NodeOutputs ck_out = sync_wait(eval_effect(ctx, ck_op, std::span(&ck_in, 1U), VideoToken{}));
  ASSERT_EQ(ck_out.status, ExecStatus::ok);
  ASSERT_EQ(ck_out.ports.size(), 1U);

  // Pass 2: builtin: "clahe"
  EffectOp clahe_op;
  clahe_op.kind = "builtin";
  clahe_op.builtin_name = "clahe";
  clahe_op.evaluated_args = {
      NamedEvaluatedParam{"clip_limit", 2.5},
      NamedEvaluatedParam{"tiles_x", std::int64_t{4}},
      NamedEvaluatedParam{"tiles_y", std::int64_t{4}},
      NamedEvaluatedParam{"strength", 0.7},
      NamedEvaluatedParam{"global_blend", 0.25},
  };
  EvaluatedInput cl_in{ExecStatus::ok, yacut::core::ExecError::none, ck_out.ports[0]};
  const NodeOutputs cl_out =
      sync_wait(eval_effect(ctx, clahe_op, std::span(&cl_in, 1U), VideoToken{}));
  ASSERT_EQ(cl_out.status, ExecStatus::ok);
  ASSERT_EQ(cl_out.ports.size(), 1U);

  // Pass 3: builtin: "color_grade"
  EffectOp cg_op;
  cg_op.kind = "builtin";
  cg_op.builtin_name = "color_grade";
  cg_op.evaluated_args = {
      NamedEvaluatedParam{"wb_gain", Vec3{1.15, 1.0, 0.8}},
      NamedEvaluatedParam{"gamma", 1.08},
  };
  EvaluatedInput cg_in{ExecStatus::ok, yacut::core::ExecError::none, cl_out.ports[0]};
  const NodeOutputs cg_out = sync_wait(eval_effect(ctx, cg_op, std::span(&cg_in, 1U), VideoToken{}));
  ASSERT_EQ(cg_out.status, ExecStatus::ok);
  ASSERT_EQ(cg_out.ports.size(), 1U);

  const std::vector<std::uint8_t> ck_bytes =
      readback_metal_working_bgra(renderer, ck_out.ports[0], kW, kH, TransferFunction::srgb);
  const std::vector<std::uint8_t> cl_bytes =
      readback_metal_working_bgra(renderer, cl_out.ports[0], kW, kH, TransferFunction::srgb);
  const std::vector<std::uint8_t> cg_bytes =
      readback_metal_working_bgra(renderer, cg_out.ports[0], kW, kH, TransferFunction::srgb);
  ASSERT_EQ(ck_bytes.size(), img.size());
  ASSERT_EQ(cl_bytes.size(), img.size());
  ASSERT_EQ(cg_bytes.size(), img.size());

  // Keyed green screen pixel must stay transparent through CLAHE -> color_grade.
  const std::size_t green_off = (std::size_t{16} * kW + 8U) * 4U;
  EXPECT_TRUE(ck_bytes[green_off + 3U] <= 5U);
  EXPECT_TRUE(cl_bytes[green_off + 3U] <= 5U);
  EXPECT_TRUE(cg_bytes[green_off + 3U] <= 5U);
  EXPECT_TRUE(cg_bytes[green_off + 0U] <= 5U);
  EXPECT_TRUE(cg_bytes[green_off + 1U] <= 5U);
  EXPECT_TRUE(cg_bytes[green_off + 2U] <= 5U);

  // Foreground subject must remain opaque, gain contrast from CLAHE, and shift warm from color_grade.
  const std::size_t subj_off = (std::size_t{16} * kW + 48U) * 4U;
  EXPECT_TRUE(cl_bytes[subj_off + 3U] >= 250U);
  EXPECT_TRUE(cg_bytes[subj_off + 3U] >= 250U);
  EXPECT_TRUE(cg_bytes[subj_off + 2U] > cl_bytes[subj_off + 2U]);
  EXPECT_TRUE(cg_bytes[subj_off + 0U] < cl_bytes[subj_off + 0U]);

  ctx.shutdown();
}
#endif
