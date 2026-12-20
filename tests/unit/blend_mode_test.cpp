// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/config.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/effect_params.hpp"
#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/core/video_types.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/draft/draft_model.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/platform/common/cpu_renderer.hpp"
#if YACUT_HAS_VULKAN
#include "yacut/platform/vulkan/vulkan_renderer.hpp"
#endif

namespace {

using yacut::core::BlendMode;
using yacut::core::BufferHandle;
using yacut::core::CachedRenderPlanBuilder;
using yacut::core::CompositorOp;
using yacut::core::EffectParams;
using yacut::core::FrameRef;
using yacut::core::RenderPlan;
using yacut::core::SequenceSpec;
using yacut::core::Timeline;
using yacut::core::Timestamp;
using yacut::core::VideoToken;
using yacut::draft::AssetOpener;
using yacut::draft::DraftChangeLevel;
using yacut::draft::DraftIdRegistry;
using yacut::draft::PathResolver;
using yacut::hal::AlphaMode;
using yacut::hal::BitDepth;
using yacut::hal::ColorConvertRequest;
using yacut::hal::ColorInfo;
using yacut::hal::ColorPrimaries;
using yacut::hal::ColorRange;
using yacut::hal::ExternalTexture;
using yacut::hal::GpuTexture;
using yacut::hal::MatrixCoefficients;
using yacut::hal::PixelFormat;
using yacut::hal::ReadbackTarget;
using yacut::hal::RenderLayer;
using yacut::hal::RenderRequest;
using yacut::hal::TextureDescriptor;
using yacut::hal::TextureKind;
using yacut::hal::TransferFunction;
using yacut::platform::common::DesktopCpuRenderer;

class StubOpener final : public AssetOpener {
 public:
  yacut::core::Status open(std::string_view /*asset_id*/,
                           std::string_view /*resolved_path*/) override {
    return yacut::core::Status{};
  }
};

float ref_srgb_to_linear(float v) noexcept {
  v = std::clamp(v, 0.0F, 1.0F);
  return (v <= 0.04045F) ? (v / 12.92F) : std::pow((v + 0.055F) / 1.055F, 2.4F);
}

float ref_linear_to_srgb(float v) noexcept {
  v = std::clamp(v, 0.0F, 1.0F);
  return (v <= 0.0031308F) ? (v * 12.92F) : (1.055F * std::pow(v, 1.0F / 2.4F) - 0.055F);
}

float ref_overlay(float b, float s) noexcept {
  return (b <= 0.5F) ? (2.0F * b * s) : (1.0F - 2.0F * (1.0F - b) * (1.0F - s));
}

float ref_soft_light(float b, float s) noexcept {
  if (s <= 0.5F) {
    return b - (1.0F - 2.0F * s) * b * (1.0F - b);
  }
  const float d = (b <= 0.25F) ? (((16.0F * b - 12.0F) * b + 4.0F) * b) : std::sqrt(b);
  return b + (2.0F * s - 1.0F) * (d - b);
}

std::array<float, 4> ref_blend_rgba(const std::array<float, 4>& dst_p,
                                    const std::array<float, 4>& src_straight, float opacity,
                                    BlendMode mode, bool linear_working) noexcept {
  const float sa = std::clamp(src_straight[3] * opacity, 0.0F, 1.0F);
  const float da = std::clamp(dst_p[3], 0.0F, 1.0F);
  const std::array<float, 3> sp{src_straight[0] * sa, src_straight[1] * sa, src_straight[2] * sa};
  const float inv_sa = 1.0F - sa;
  const float inv_da = 1.0F - da;
  std::array<float, 4> out{0.0F, 0.0F, 0.0F, 0.0F};

  if (mode == BlendMode::source_over) {
    for (std::size_t c = 0; c < 3; ++c) {
      out[c] = sp[c] + dst_p[c] * inv_sa;
    }
    out[3] = sa + da * inv_sa;
    return out;
  }
  if (mode == BlendMode::add) {
    for (std::size_t c = 0; c < 3; ++c) {
      out[c] = sp[c] + dst_p[c];
    }
    out[3] = sa + da * inv_sa;
    return out;
  }
  if (mode == BlendMode::multiply) {
    for (std::size_t c = 0; c < 3; ++c) {
      out[c] = dst_p[c] * (sp[c] + inv_sa);
    }
    out[3] = da;
    return out;
  }
  if (mode == BlendMode::screen) {
    for (std::size_t c = 0; c < 3; ++c) {
      out[c] = sp[c] * (1.0F - dst_p[c]) + dst_p[c];
    }
    out[3] = sa + da * inv_sa;
    return out;
  }
  // overlay / soft_light
  if (sa <= 1e-6F) {
    return dst_p;
  }
  for (std::size_t c = 0; c < 3; ++c) {
    float cs = std::clamp(sp[c] / sa, 0.0F, 1.0F);
    float cd = (da > 1e-6F) ? std::clamp(dst_p[c] / da, 0.0F, 1.0F) : 0.0F;
    if (linear_working) {
      cs = ref_linear_to_srgb(cs);
      cd = ref_linear_to_srgb(cd);
    }
    float b = (mode == BlendMode::overlay) ? ref_overlay(cd, cs) : ref_soft_light(cd, cs);
    if (linear_working) {
      b = ref_srgb_to_linear(b);
    }
    out[c] = sa * da * b + inv_da * sp[c] + inv_sa * dst_p[c];
  }
  out[3] = sa + da * inv_sa;
  return out;
}

FrameRef make_cpu_solid_bgra(DesktopCpuRenderer& renderer, std::uint32_t w, std::uint32_t h,
                             std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
  BufferHandle handle =
      renderer.context()
          .texture_pool(TextureDescriptor{TextureKind::cpu_buffer, PixelFormat::bgra8, w, h})
          .acquire();
  if (!handle.valid()) {
    return {};
  }
  auto* tex = handle.as<GpuTexture>();
  tex->color.alpha = AlphaMode::straight;
  auto* px = static_cast<std::uint8_t*>(const_cast<void*>(tex->native_texture));
  for (std::size_t i = 0; i < static_cast<std::size_t>(w) * h; ++i) {
    px[i * 4 + 0] = b;
    px[i * 4 + 1] = g;
    px[i * 4 + 2] = r;
    px[i * 4 + 3] = a;
  }
  return FrameRef(std::move(handle));
}

}  // namespace

TEST(BlendMode, DraftParsingDefaultAllModesRoundTripAndL1HotUpdate) {
  const std::string base_json = R"({
    "version": 1,
    "canvas": { "width": 640, "height": 360 },
    "assets": { "a1": "clip1.mp4", "a2": "clip2.mp4", "au": "bgm.mp3" },
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          { "id": "c1", "type": "video", "asset": "a1", "timeline": { "start": 0, "end": 1000 }, "source": { "in": 0 } }
        ]
      },
      {
        "id": "v2",
        "kind": "video",
        "clips": [
          { "id": "c2", "type": "video", "asset": "a2", "timeline": { "start": 0, "end": 1000 }, "source": { "in": 0 } }
        ]
      },
      {
        "id": "a_track",
        "kind": "audio",
        "clips": [
          { "id": "ac1", "type": "audio", "asset": "au", "timeline": { "start": 0, "end": 1000 }, "source": { "in": 0 } }
        ]
      }
    ]
  })";

  // Helper to apply an L1 params patch and produce a new DraftDocument snapshot.
  auto make_patched_doc = [](const yacut::draft::DraftDocument& base, std::string_view patch,
                             std::vector<std::string>& warnings,
                             yacut::core::Status* out_status = nullptr) {
    yacut::draft::DraftDocument next = base;
    auto params = std::make_shared<yacut::draft::DraftParams>(*base.params);
    const auto st = yacut::draft::apply_params_patch(*params, *base.topology, patch, &warnings);
    if (out_status != nullptr) {
      *out_status = st;
    }
    next.params = std::move(params);
    return next;
  };

  // 1) Omitted blend_mode defaults to BlendMode::source_over and matches explicit "normal"/"source_over".
  auto parsed_default = yacut::draft::parse_draft(base_json);
  ASSERT_TRUE(parsed_default.has_value());
  EXPECT_TRUE(parsed_default.value().warnings.empty());
  const auto& doc_default = parsed_default.value().document;
  EXPECT_EQ(doc_default.params->clip_params("v2", "c2").blend_mode, BlendMode::source_over);

  {
    std::vector<std::string> w;
    const auto doc_normal =
        make_patched_doc(doc_default, R"({"clips":{"c2":{"blend_mode":"normal"}}})", w);
    EXPECT_TRUE(w.empty());
    EXPECT_EQ(yacut::draft::diff_draft_level(doc_default, doc_normal), DraftChangeLevel::none);
  }
  {
    std::vector<std::string> w;
    const auto doc_so =
        make_patched_doc(doc_default, R"({"clips":{"c2":{"blend_mode":"source_over"}}})", w);
    EXPECT_TRUE(w.empty());
    EXPECT_EQ(yacut::draft::diff_draft_level(doc_default, doc_so), DraftChangeLevel::none);
  }

  // serialize_draft must omit default blend_mode.
  const std::string dumped_default = yacut::draft::serialize_draft(doc_default);
  EXPECT_EQ(dumped_default.find("blend_mode"), std::string::npos);

  // 2) Compile draft once and test all 6 modes + L1 hot-update + RenderPlan propagation.
  PathResolver paths("/virtual");
  StubOpener opener;
  DraftIdRegistry registry;
  auto compiled = yacut::draft::compile_draft(doc_default, paths, opener, &registry);
  ASSERT_TRUE(compiled.has_value());

  auto spec = std::make_shared<SequenceSpec>();
  spec->timeline = std::make_shared<Timeline>(compiled.value().timeline);
  spec->canvas_width = compiled.value().canvas_width;
  spec->canvas_height = compiled.value().canvas_height;

  CachedRenderPlanBuilder cached_builder;
  const std::array<std::pair<const char*, BlendMode>, 6> kModes{{
      {"normal", BlendMode::source_over},
      {"add", BlendMode::add},
      {"multiply", BlendMode::multiply},
      {"screen", BlendMode::screen},
      {"overlay", BlendMode::overlay},
      {"soft_light", BlendMode::soft_light},
  }};

  for (const auto& [name, expected_mode] : kModes) {
    const std::string patch =
        std::string(R"({"clips":{"c2":{"blend_mode":")") + name + R"("}}})";
    std::vector<std::string> w;
    const auto doc = make_patched_doc(doc_default, patch, w);
    EXPECT_TRUE(w.empty());
    EXPECT_EQ(doc.params->clip_params("v2", "c2").blend_mode, expected_mode);

    const DraftChangeLevel lvl = yacut::draft::diff_draft_level(doc_default, doc);
    EXPECT_EQ(lvl, expected_mode == BlendMode::source_over ? DraftChangeLevel::none
                                                           : DraftChangeLevel::l1_params);
    EXPECT_TRUE(yacut::draft::draft_audio_params_equal(doc_default, doc));

    // serialize_draft round-trip
    const std::string dumped = yacut::draft::serialize_draft(doc);
    if (expected_mode == BlendMode::source_over) {
      EXPECT_EQ(dumped.find("blend_mode"), std::string::npos);
    } else {
      EXPECT_NE(dumped.find("blend_mode"), std::string::npos);
      EXPECT_NE(dumped.find(name), std::string::npos);
    }
    auto reparsed = yacut::draft::parse_draft(dumped);
    ASSERT_TRUE(reparsed.has_value());
    EXPECT_EQ(reparsed.value().document.params->clip_params("v2", "c2").blend_mode, expected_mode);

    // L1 EffectParams -> RenderPlan (both fresh and CachedRenderPlanBuilder)
    const auto v1_track = compiled.value().track_ids.at("v1");
    const auto v2_track = compiled.value().track_ids.at("v2");
    const EffectParams ep = yacut::draft::build_effect_params(doc, registry);
    const RenderPlan plan_fresh =
        yacut::core::build_render_plan(*spec, Timestamp{100'000'000}, &ep);
    const RenderPlan plan_cached = cached_builder.build(spec, Timestamp{100'000'000}, &ep);
    for (const RenderPlan* plan : {&plan_fresh, &plan_cached}) {
      ASSERT_FALSE(plan->empty());
      const auto* comp = std::get_if<CompositorOp>(&plan->nodes[plan->root].op);
      ASSERT_TRUE(comp != nullptr);
      bool found_v1 = false;
      bool found_v2 = false;
      for (const auto& layer : comp->layers) {
        if (layer.track == v1_track) {
          found_v1 = true;
          EXPECT_EQ(layer.blend_mode, BlendMode::source_over);
        } else if (layer.track == v2_track) {
          found_v2 = true;
          EXPECT_EQ(layer.blend_mode, expected_mode);
        }
      }
      EXPECT_TRUE(found_v1);
      EXPECT_TRUE(found_v2);
    }
  }

  // 3) Reset to default via null in L1 patch + invalid/audio warnings.
  {
    std::vector<std::string> w1;
    const auto to_overlay =
        make_patched_doc(doc_default, R"({"clips":{"c2":{"blend_mode":"overlay"}}})", w1);
    EXPECT_TRUE(w1.empty());
    std::vector<std::string> w2;
    const auto reset_null =
        make_patched_doc(to_overlay, R"({"clips":{"c2":{"blend_mode":null}}})", w2);
    EXPECT_TRUE(w2.empty());
    EXPECT_EQ(reset_null.params->clip_params("v2", "c2").blend_mode, BlendMode::source_over);
  }
  {
    std::vector<std::string> w;
    const auto bad_mode =
        make_patched_doc(doc_default, R"({"clips":{"c2":{"blend_mode":"bogus"}}})", w);
    EXPECT_FALSE(w.empty());
    EXPECT_EQ(bad_mode.params->clip_params("v2", "c2").blend_mode, BlendMode::source_over);
  }
  {
    std::vector<std::string> w;
    const auto audio_mode =
        make_patched_doc(doc_default, R"({"clips":{"ac1":{"blend_mode":"screen"}}})", w);
    EXPECT_FALSE(w.empty());
    EXPECT_EQ(audio_mode.params->clip_params("a_track", "ac1").blend_mode, BlendMode::source_over);
  }
}

TEST(BlendMode, CpuRendererAllSixModesPixelAccuracy) {
  DesktopCpuRenderer renderer;
  constexpr std::uint32_t kW = 8;
  constexpr std::uint32_t kH = 8;

  // Base color: RGB = (64, 192, 128) -> covers b <= 0.5 (64/255), b > 0.5 (192/255), mid (128/255)
  // Top color:  RGB = (153, 102, 204) -> covers s > 0.5 and s <= 0.5
  const std::array<std::uint8_t, 4> base_rgba{64, 192, 128, 255};
  const std::array<std::uint8_t, 4> top_rgba{153, 102, 204, 255};

  FrameRef base_frame =
      make_cpu_solid_bgra(renderer, kW, kH, base_rgba[0], base_rgba[1], base_rgba[2], base_rgba[3]);
  FrameRef top_frame =
      make_cpu_solid_bgra(renderer, kW, kH, top_rgba[0], top_rgba[1], top_rgba[2], top_rgba[3]);
  ASSERT_TRUE(base_frame.valid());
  ASSERT_TRUE(top_frame.valid());

  const std::array<BlendMode, 6> kModes{BlendMode::source_over, BlendMode::add,
                                        BlendMode::multiply,    BlendMode::screen,
                                        BlendMode::overlay,     BlendMode::soft_light};
  const std::array<float, 2> kOpacities{1.0F, 0.5F};

  for (BlendMode mode : kModes) {
    for (float opacity : kOpacities) {
      std::array<RenderLayer, 2> layers;
      layers[0].texture = base_frame;
      layers[0].opacity = 1.0F;
      layers[0].blend = BlendMode::source_over;
      layers[1].texture = top_frame;
      layers[1].opacity = opacity;
      layers[1].blend = mode;

      RenderRequest req;
      req.layers = layers;
      req.output = TextureDescriptor{TextureKind::cpu_buffer, PixelFormat::bgra8, kW, kH};
      auto res = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
      ASSERT_TRUE(res.has_value());

      const auto* tex = res.value().frame.as<GpuTexture>();
      const auto* px = static_cast<const std::uint8_t*>(tex->native_texture);

      const std::array<float, 4> dst_f{base_rgba[0] / 255.0F, base_rgba[1] / 255.0F,
                                       base_rgba[2] / 255.0F, 1.0F};
      const std::array<float, 4> src_f{top_rgba[0] / 255.0F, top_rgba[1] / 255.0F,
                                       top_rgba[2] / 255.0F, 1.0F};
      const auto expected = ref_blend_rgba(dst_f, src_f, opacity, mode, /*linear_working=*/false);

      const int exp_r = static_cast<int>(std::lround(std::clamp(expected[0], 0.0F, 1.0F) * 255.0F));
      const int exp_g = static_cast<int>(std::lround(std::clamp(expected[1], 0.0F, 1.0F) * 255.0F));
      const int exp_b = static_cast<int>(std::lround(std::clamp(expected[2], 0.0F, 1.0F) * 255.0F));

      // Output is BGRA8
      EXPECT_NEAR(static_cast<int>(px[2]), exp_r, 2);
      EXPECT_NEAR(static_cast<int>(px[1]), exp_g, 2);
      EXPECT_NEAR(static_cast<int>(px[0]), exp_b, 2);
      EXPECT_EQ(px[3], std::uint8_t{255});
    }
  }
}

#if YACUT_HAS_VULKAN
namespace {

using yacut::platform::vulkan::VulkanRenderer;

FrameRef upload_vk_bgra8(VulkanRenderer& renderer, std::uint32_t w, std::uint32_t h, std::uint8_t r,
                         std::uint8_t g, std::uint8_t b, std::uint8_t a,
                         TransferFunction tf = TransferFunction::srgb) {
  std::vector<std::uint8_t> buf(static_cast<std::size_t>(w) * h * 4U);
  for (std::size_t i = 0; i < static_cast<std::size_t>(w) * h; ++i) {
    buf[i * 4 + 0] = b;
    buf[i * 4 + 1] = g;
    buf[i * 4 + 2] = r;
    buf[i * 4 + 3] = a;
  }
  ExternalTexture ext;
  ext.native_handle = buf.data();
  ext.kind = TextureKind::cpu_buffer;
  ext.format = PixelFormat::bgra8;
  ext.width = w;
  ext.height = h;
  ext.color = ColorInfo{ColorPrimaries::bt709, tf, MatrixCoefficients::identity, ColorRange::full,
                        BitDepth::bit8, AlphaMode::straight};
  auto imp = renderer.context().import_texture(ext);
  return imp ? imp.value().frame : FrameRef{};
}

FrameRef convert_vk_to_linear16f(VulkanRenderer& renderer, const FrameRef& src_srgb,
                                 std::uint32_t w, std::uint32_t h) {
  ColorConvertRequest creq;
  creq.input = src_srgb;
  creq.output_width = w;
  creq.output_height = h;
  creq.output_format = PixelFormat::rgba16f;
  creq.output_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::linear,
                                MatrixCoefficients::identity, ColorRange::full, BitDepth::float16,
                                AlphaMode::premultiplied};
  auto res = yacut::core::sync_wait(renderer.render(creq, VideoToken{}));
  return res ? res.value().frame : FrameRef{};
}

}  // namespace

TEST(BlendMode, VulkanBgra8AllSixModesPixelAccuracy) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  constexpr std::uint32_t kW = 16;
  constexpr std::uint32_t kH = 16;
  const std::array<std::uint8_t, 4> base_rgba{64, 192, 128, 255};
  const std::array<std::uint8_t, 4> top_rgba{153, 102, 204, 255};

  FrameRef base_tex =
      upload_vk_bgra8(renderer, kW, kH, base_rgba[0], base_rgba[1], base_rgba[2], base_rgba[3]);
  FrameRef top_tex =
      upload_vk_bgra8(renderer, kW, kH, top_rgba[0], top_rgba[1], top_rgba[2], top_rgba[3]);
  ASSERT_TRUE(base_tex.valid());
  ASSERT_TRUE(top_tex.valid());

  const std::array<BlendMode, 6> kModes{BlendMode::source_over, BlendMode::add,
                                        BlendMode::multiply,    BlendMode::screen,
                                        BlendMode::overlay,     BlendMode::soft_light};
  const std::array<float, 2> kOpacities{1.0F, 0.5F};

  for (BlendMode mode : kModes) {
    for (float opacity : kOpacities) {
      std::array<RenderLayer, 2> layers;
      layers[0].texture = base_tex;
      layers[0].opacity = 1.0F;
      layers[0].blend = BlendMode::source_over;
      layers[1].texture = top_tex;
      layers[1].opacity = opacity;
      layers[1].blend = mode;

      RenderRequest req;
      req.layers = layers;
      req.output = TextureDescriptor{TextureKind::cpu_buffer, PixelFormat::bgra8, kW, kH};
      req.output_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::srgb,
                                   MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8};
      auto res = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
      ASSERT_TRUE(res.has_value());

      const auto* tex = res.value().frame.as<GpuTexture>();
      const auto* px = static_cast<const std::uint8_t*>(tex->native_texture);

      const std::array<float, 4> dst_f{base_rgba[0] / 255.0F, base_rgba[1] / 255.0F,
                                       base_rgba[2] / 255.0F, 1.0F};
      const std::array<float, 4> src_f{top_rgba[0] / 255.0F, top_rgba[1] / 255.0F,
                                       top_rgba[2] / 255.0F, 1.0F};
      const auto expected = ref_blend_rgba(dst_f, src_f, opacity, mode, /*linear_working=*/false);

      const int exp_r = static_cast<int>(std::lround(std::clamp(expected[0], 0.0F, 1.0F) * 255.0F));
      const int exp_g = static_cast<int>(std::lround(std::clamp(expected[1], 0.0F, 1.0F) * 255.0F));
      const int exp_b = static_cast<int>(std::lround(std::clamp(expected[2], 0.0F, 1.0F) * 255.0F));

      // Check center pixel (BGRA8)
      const std::size_t off = (static_cast<std::size_t>(kH / 2) * kW + (kW / 2)) * 4U;
      EXPECT_NEAR(static_cast<int>(px[off + 2]), exp_r, 2);
      EXPECT_NEAR(static_cast<int>(px[off + 1]), exp_g, 2);
      EXPECT_NEAR(static_cast<int>(px[off + 0]), exp_b, 2);
      EXPECT_EQ(px[off + 3], std::uint8_t{255});
    }
  }
}

TEST(BlendMode, VulkanRgba16fLinearAllSixModesAndPerceptionAlignedOverlaySoftLight) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  constexpr std::uint32_t kW = 16;
  constexpr std::uint32_t kH = 16;
  const std::array<std::uint8_t, 4> base_srgb{64, 192, 128, 255};
  const std::array<std::uint8_t, 4> top_srgb{153, 102, 204, 255};

  FrameRef base_u8 =
      upload_vk_bgra8(renderer, kW, kH, base_srgb[0], base_srgb[1], base_srgb[2], base_srgb[3]);
  FrameRef top_u8 =
      upload_vk_bgra8(renderer, kW, kH, top_srgb[0], top_srgb[1], top_srgb[2], top_srgb[3]);
  ASSERT_TRUE(base_u8.valid());
  ASSERT_TRUE(top_u8.valid());

  FrameRef base_lin = convert_vk_to_linear16f(renderer, base_u8, kW, kH);
  FrameRef top_lin = convert_vk_to_linear16f(renderer, top_u8, kW, kH);
  ASSERT_TRUE(base_lin.valid());
  ASSERT_TRUE(top_lin.valid());

  const ColorInfo linear_color{ColorPrimaries::bt709, TransferFunction::linear,
                               MatrixCoefficients::identity, ColorRange::full, BitDepth::float16,
                               AlphaMode::premultiplied};
  const ColorInfo srgb_color{ColorPrimaries::bt709, TransferFunction::srgb,
                             MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8,
                             AlphaMode::premultiplied};

  const std::array<BlendMode, 6> kModes{BlendMode::source_over, BlendMode::add,
                                        BlendMode::multiply,    BlendMode::screen,
                                        BlendMode::overlay,     BlendMode::soft_light};
  const std::array<float, 2> kOpacities{1.0F, 0.5F};

  for (BlendMode mode : kModes) {
    for (float opacity : kOpacities) {
      std::array<RenderLayer, 2> layers;
      layers[0].texture = base_lin;
      layers[0].opacity = 1.0F;
      layers[0].blend = BlendMode::source_over;
      layers[1].texture = top_lin;
      layers[1].opacity = opacity;
      layers[1].blend = mode;

      RenderRequest req;
      req.layers = layers;
      req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::rgba16f, kW, kH};
      req.output_color = linear_color;
      auto res = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
      ASSERT_TRUE(res.has_value());

      std::vector<std::uint8_t> out_bgra(static_cast<std::size_t>(kW) * kH * 4U, 0);
      ReadbackTarget target;
      target.data = out_bgra.data();
      target.width = kW;
      target.height = kH;
      target.format = PixelFormat::bgra8;
      target.output_color = srgb_color;
      ASSERT_TRUE(renderer.context().readback(res.value().frame, target).ok());

      const std::array<float, 4> dst_lin{ref_srgb_to_linear(base_srgb[0] / 255.0F),
                                         ref_srgb_to_linear(base_srgb[1] / 255.0F),
                                         ref_srgb_to_linear(base_srgb[2] / 255.0F), 1.0F};
      const std::array<float, 4> src_lin{ref_srgb_to_linear(top_srgb[0] / 255.0F),
                                         ref_srgb_to_linear(top_srgb[1] / 255.0F),
                                         ref_srgb_to_linear(top_srgb[2] / 255.0F), 1.0F};
      const auto exp_lin = ref_blend_rgba(dst_lin, src_lin, opacity, mode, /*linear_working=*/true);

      const int exp_r = static_cast<int>(std::lround(ref_linear_to_srgb(exp_lin[0]) * 255.0F));
      const int exp_g = static_cast<int>(std::lround(ref_linear_to_srgb(exp_lin[1]) * 255.0F));
      const int exp_b = static_cast<int>(std::lround(ref_linear_to_srgb(exp_lin[2]) * 255.0F));

      const std::size_t off = (static_cast<std::size_t>(kH / 2) * kW + (kW / 2)) * 4U;
      // Allow +/-3 for fp16 + sRGB readback TPDF dither
      EXPECT_NEAR(static_cast<int>(out_bgra[off + 2]), exp_r, 3);
      EXPECT_NEAR(static_cast<int>(out_bgra[off + 1]), exp_g, 3);
      EXPECT_NEAR(static_cast<int>(out_bgra[off + 0]), exp_b, 3);
      EXPECT_EQ(out_bgra[off + 3], std::uint8_t{255});
    }
  }
}

TEST(BlendMode, VulkanPingPongSubRegionPreservesBackdropAndMultiLayerStress) {
  VulkanRenderer renderer;
  if (!renderer.valid()) {
    return;
  }

  constexpr std::uint32_t kW = 32;
  constexpr std::uint32_t kH = 32;

  // 1) Sub-region overlay on right half only: left half must retain exact backdrop color.
  FrameRef base_tex = upload_vk_bgra8(renderer, kW, kH, 80, 140, 200, 255);
  FrameRef top_tex = upload_vk_bgra8(renderer, kW / 2, kH, 200, 60, 120, 255);
  ASSERT_TRUE(base_tex.valid());
  ASSERT_TRUE(top_tex.valid());

  {
    std::array<RenderLayer, 2> layers;
    layers[0].texture = base_tex;
    layers[0].opacity = 1.0F;
    layers[0].blend = BlendMode::source_over;
    layers[1].texture = top_tex;
    layers[1].opacity = 1.0F;
    layers[1].blend = BlendMode::overlay;
    layers[1].transform[12] = static_cast<float>(kW / 2);  // translate X to right half

    RenderRequest req;
    req.layers = layers;
    req.output = TextureDescriptor{TextureKind::cpu_buffer, PixelFormat::bgra8, kW, kH};
    req.output_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::srgb,
                                 MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8};
    auto res = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
    ASSERT_TRUE(res.has_value());

    const auto* tex = res.value().frame.as<GpuTexture>();
    const auto* px = static_cast<const std::uint8_t*>(tex->native_texture);

    // Left half pixel (4, 16) -> untouched backdrop (R=80, G=140, B=200)
    const std::size_t left_off = (16U * kW + 4U) * 4U;
    EXPECT_NEAR(static_cast<int>(px[left_off + 2]), 80, 1);
    EXPECT_NEAR(static_cast<int>(px[left_off + 1]), 140, 1);
    EXPECT_NEAR(static_cast<int>(px[left_off + 0]), 200, 1);

    // Right half pixel (24, 16) -> overlay(base, top)
    const auto exp = ref_blend_rgba({80.0F / 255.0F, 140.0F / 255.0F, 200.0F / 255.0F, 1.0F},
                                    {200.0F / 255.0F, 60.0F / 255.0F, 120.0F / 255.0F, 1.0F}, 1.0F,
                                    BlendMode::overlay, false);
    const std::size_t right_off = (16U * kW + 24U) * 4U;
    EXPECT_NEAR(static_cast<int>(px[right_off + 2]),
                static_cast<int>(std::lround(exp[0] * 255.0F)), 2);
    EXPECT_NEAR(static_cast<int>(px[right_off + 1]),
                static_cast<int>(std::lround(exp[1] * 255.0F)), 2);
    EXPECT_NEAR(static_cast<int>(px[right_off + 0]),
                static_cast<int>(std::lround(exp[2] * 255.0F)), 2);
  }

  // 2) Multi-layer stress test: 11 layers mixing fixed-function and ping-pong blend modes
  //    (tests odd/even ping-pong parity, pass transitions, and both cpu_buffer + native_texture).
  struct LayerSpec {
    std::array<std::uint8_t, 4> rgba;
    float opacity;
    BlendMode mode;
  };
  const std::vector<LayerSpec> specs{
      {{40, 80, 120, 255}, 1.0F, BlendMode::source_over},
      {{60, 40, 30, 255}, 0.5F, BlendMode::screen},
      {{180, 110, 90, 255}, 0.6F, BlendMode::overlay},     // ping-pong #1 (odd)
      {{20, 30, 15, 255}, 0.4F, BlendMode::add},           // resume fixed-function
      {{200, 180, 160, 255}, 0.5F, BlendMode::multiply},
      {{90, 190, 140, 255}, 0.7F, BlendMode::soft_light},  // ping-pong #2 (even)
      {{110, 70, 200, 255}, 0.5F, BlendMode::overlay},     // ping-pong #3 (odd)
      {{50, 90, 40, 255}, 0.4F, BlendMode::screen},        // resume fixed-function
      {{160, 130, 100, 255}, 0.5F, BlendMode::soft_light}, // ping-pong #4 (even)
      {{100, 150, 200, 255}, 0.3F, BlendMode::source_over},
      {{140, 80, 170, 255}, 0.6F, BlendMode::overlay},     // ping-pong #5 (odd!)
  };

  std::vector<RenderLayer> layers;
  layers.reserve(specs.size());
  std::array<float, 4> ref_acc{0.0F, 0.0F, 0.0F, 1.0F};
  for (const LayerSpec& s : specs) {
    FrameRef tex = upload_vk_bgra8(renderer, kW, kH, s.rgba[0], s.rgba[1], s.rgba[2], s.rgba[3]);
    ASSERT_TRUE(tex.valid());
    RenderLayer rl;
    rl.texture = std::move(tex);
    rl.opacity = s.opacity;
    rl.blend = s.mode;
    layers.push_back(std::move(rl));

    ref_acc = ref_blend_rgba(
        ref_acc, {s.rgba[0] / 255.0F, s.rgba[1] / 255.0F, s.rgba[2] / 255.0F, s.rgba[3] / 255.0F},
        s.opacity, s.mode, /*linear_working=*/false);
    for (std::size_t c = 0; c < 4; ++c) {
      ref_acc[c] = std::clamp(ref_acc[c], 0.0F, 1.0F);
    }
  }

  const int exp_r = static_cast<int>(std::lround(ref_acc[0] * 255.0F));
  const int exp_g = static_cast<int>(std::lround(ref_acc[1] * 255.0F));
  const int exp_b = static_cast<int>(std::lround(ref_acc[2] * 255.0F));

  // Verify cpu_buffer output (odd swap parity!)
  {
    RenderRequest req;
    req.layers = layers;
    req.output = TextureDescriptor{TextureKind::cpu_buffer, PixelFormat::bgra8, kW, kH};
    req.output_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::srgb,
                                 MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8};
    auto res = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
    ASSERT_TRUE(res.has_value());
    const auto* tex = res.value().frame.as<GpuTexture>();
    const auto* px = static_cast<const std::uint8_t*>(tex->native_texture);
    const std::size_t off = (16U * kW + 16U) * 4U;
    EXPECT_NEAR(static_cast<int>(px[off + 2]), exp_r, 5);
    EXPECT_NEAR(static_cast<int>(px[off + 1]), exp_g, 5);
    EXPECT_NEAR(static_cast<int>(px[off + 0]), exp_b, 5);
    EXPECT_EQ(px[off + 3], std::uint8_t{255});
  }

  // Verify native_texture output + readback (odd swap parity!)
  {
    RenderRequest req;
    req.layers = layers;
    req.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::bgra8, kW, kH};
    req.output_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::srgb,
                                 MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8};
    auto res = yacut::core::sync_wait(renderer.compositor_renderer()->render(req, VideoToken{}));
    ASSERT_TRUE(res.has_value());
    std::vector<std::uint8_t> out_bgra(static_cast<std::size_t>(kW) * kH * 4U, 0);
    ReadbackTarget target;
    target.data = out_bgra.data();
    target.width = kW;
    target.height = kH;
    target.format = PixelFormat::bgra8;
    target.output_color = req.output_color;
    ASSERT_TRUE(renderer.context().readback(res.value().frame, target).ok());
    const std::size_t off = (16U * kW + 16U) * 4U;
    EXPECT_NEAR(static_cast<int>(out_bgra[off + 2]), exp_r, 5);
    EXPECT_NEAR(static_cast<int>(out_bgra[off + 1]), exp_g, 5);
    EXPECT_NEAR(static_cast<int>(out_bgra[off + 0]), exp_b, 5);
    EXPECT_EQ(out_bgra[off + 3], std::uint8_t{255});
  }
}
#endif
