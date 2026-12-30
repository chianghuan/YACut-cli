// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <chrono>
#include <cstdint>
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
#include "yacut/core/executor/thread_pool_executor.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/core/runtime/render_plan_executor.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/draft/draft_model.hpp"
#include "yacut/draft/draft_validator.hpp"

namespace {

using namespace yacut::core;
using namespace yacut::draft;

Timestamp ms(std::int64_t v) { return std::chrono::milliseconds(v); }

bool has_issue(const ValidationReport& report, ValidationSeverity sev, std::string_view code,
               std::string_view path = {}) {
  return std::any_of(report.issues.begin(), report.issues.end(), [&](const ValidationIssue& i) {
    if (i.severity != sev || i.code != code) {
      return false;
    }
    return path.empty() || i.path == path;
  });
}

class RecordingAssetOpener final : public AssetOpener {
 public:
  explicit RecordingAssetOpener(bool allow_media = true) : allow_media_(allow_media) {}

  Status open(std::string_view asset_id, std::string_view resolved_path) override {
    std::lock_guard<std::mutex> lock(mutex_);
    opened_ids_.emplace_back(asset_id);
    opened_paths_.emplace_back(resolved_path);
    return allow_media_ ? Status{} : Status{ErrorCode::invalid_argument};
  }

  std::size_t open_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return opened_ids_.size();
  }

  std::vector<std::string> opened_ids() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return opened_ids_;
  }

 private:
  bool allow_media_ = true;
  mutable std::mutex mutex_;
  std::vector<std::string> opened_ids_;
  std::vector<std::string> opened_paths_;
};

SequenceSpec to_sequence_spec(const LoadResult& loaded) {
  SequenceSpec spec;
  spec.timeline = std::make_shared<const Timeline>(loaded.timeline);
  spec.canvas_width = loaded.canvas_width;
  spec.canvas_height = loaded.canvas_height;
  spec.logical_canvas_width = loaded.canvas_width;
  spec.logical_canvas_height = loaded.canvas_height;
  spec.clip_effects = loaded.clip_effects;
  spec.generator_clips = loaded.generator_clips;
  spec.track_modifiers = loaded.track_modifiers;
  return spec;
}

FrameRef make_tagged_frame(FrameBufferPool& pool, std::uint32_t tag) {
  BufferHandle h = pool.acquire();
  *static_cast<std::uint32_t*>(h.data()) = tag;
  return FrameRef(std::move(h));
}

std::uint32_t read_tag(const FrameRef& frame) {
  if (!frame.valid()) {
    return 0U;
  }
  return *static_cast<const std::uint32_t*>(frame.payload());
}

}  // namespace

TEST(GeneratorAndMultiOutletPlan, RoundTripCodecAndDiffDraftLevelBoundaries) {
  constexpr std::string_view kFullDraft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "bg_vid": "media/bg.mp4",
      "legacy_svg": "vectors/legacy_icon.svg",
      "legacy_lottie": "anims/legacy_intro.json",
      "ext_vec": {"kind": "vector", "path": "vectors/badge.svg"},
      "inline_badge": {
        "svg": "<svg viewBox=\"0 0 320 120\"><rect id=\"badge\" width=\"320\" height=\"120\" fill=\"#0F172A\"/></svg>"
      },
      "chart_gen": {
        "kind": "inline_effect",
        "effect_kind": "generator",
        "view_box": [640, 360],
        "bounds_padding": [12, 16, 12, 16],
        "outputs": ["final", "mask"],
        "params": [
          {"name": "title", "type": "string", "default": "Quarterly Revenue"},
          {"name": "accent", "type": "rgba", "default": "#38BDF8"},
          {"name": "gain", "type": "f64", "default": 1.0, "min": 0.0, "max": 4.0},
          {"name": "series", "type": "json", "default": [{"label": "Q1", "val": 45}, {"label": "Q2", "val": 92}]},
          {"name": "config", "type": "json", "default": {"grid": true, "unit": "$M"}}
        ],
        "shaders": {
          "bloom": {
            "glsl": "vec4 effect_main(vec2 uv) { return texture(u_input_a, uv); }",
            "entry_point": "frag_main",
            "textures": [{"binding": 1, "name": "u_input_a", "source": "prev_pass", "filter": "linear"}],
            "uniform_map": {"u_gain": "gain", "u_unused": null}
          }
        },
        "entry_shader": "bloom",
        "lua": "function eval(sys, p) return svg.render('<svg viewBox=\"0 0 640 360\"/>') end",
        "lua_function": "eval",
        "svgs": {
          "logo.svg": "<svg viewBox=\"0 0 64 64\"><circle cx=\"32\" cy=\"32\" r=\"28\"/></svg>"
        }
      },
      "matte_keyer": {
        "kind": "inline_effect",
        "effect_kind": "filter",
        "outputs": ["final", "mask"],
        "params": [
          {"name": "threshold", "type": "f64", "default": 0.5}
        ],
        "glsl": "vec4 effect_main(vec2 uv) { return texture(u_input_a, uv); }"
      },
      "wipe_tr": {
        "kind": "inline_effect",
        "effect_kind": "transition",
        "glsl": "vec4 effect_main(vec2 uv) { return mix(texture(u_input_a, uv), texture(u_input_b, uv), u_progress); }"
      }
    },
    "tracks": [
      {
        "id": "v_base",
        "kind": "video",
        "clips": [
          {
            "id": "c_vid",
            "type": "video",
            "asset": "bg_vid",
            "timeline": {"start": 0, "end": 4000},
            "source": {"in": 0},
            "effects": [{"id": "fx_keyer", "asset": "matte_keyer"}]
          },
          {
            "id": "c_legacy_lot",
            "type": "video",
            "asset": "legacy_lottie",
            "timeline": {"start": 4000, "end": 6000},
            "source": {"in": 0}
          }
        ],
        "transitions": [
          {"id": "tr_1", "from_clip": "c_vid", "to_clip": "c_legacy_lot", "duration": 500, "asset": "wipe_tr"}
        ]
      },
      {
        "id": "v_sticker",
        "kind": "video",
        "matte": {"from_effect": "fx_keyer", "port": "mask", "mode": "inv_alpha"},
        "clips": [
          {
            "id": "c_svg_gen",
            "type": "generator",
            "asset": "inline_badge",
            "timeline": {"start": 0, "end": 3000}
          },
          {
            "id": "c_legacy_svg",
            "type": "image",
            "asset": "legacy_svg",
            "timeline": {"start": 3000, "end": 6000}
          }
        ]
      },
      {
        "id": "v_chart",
        "kind": "video",
        "clips": [
          {
            "id": "c_chart",
            "type": "generator",
            "asset": "chart_gen",
            "timeline": {"start": 500, "end": 5500},
            "source": {"in": 200},
            "speed": 1.25,
            "reversed": true
          }
        ]
      }
    ],
    "params": {
      "clips": {
        "c_svg_gen": {
          "scale": 2.0,
          "sizing_mode": "native_size",
          "vector_style": {
            "trim_start": 0.05,
            "trim_end": {
              "keyframes": [
                {"t": 0, "v": 0.0, "easing": "ease_out"},
                {"t": 1500, "v": 1.0}
              ]
            },
            "trim_offset": 0.1,
            "global": {
              "stroke": "#38BDF8",
              "stroke_width": 3.0,
              "opacity": 0.95
            },
            "overrides": {
              "badge": {
                "fill": {
                  "type": "rgba",
                  "keyframes": [
                    {"t": 0, "v": "#0F172AE6"},
                    {"t": 1500, "v": [0.2, 0.4, 0.8, 1.0]}
                  ]
                },
                "visible": true
              }
            }
          }
        },
        "c_chart": {
          "args": {
            "title": "FY26 Growth",
            "accent": {"type": "rgba", "value": "#22D3EE"},
            "gain": {"type": "f64", "keyframes": [{"t": 0, "v": 0.5}, {"t": 2000, "v": 1.5}]},
            "series": [{"label": "Q1", "val": 45}, {"label": "Q2", "val": 92}, {"label": "Q3", "val": 128}],
            "config": {"grid": false, "unit": "$B"}
          }
        }
      },
      "effects": {
        "fx_keyer": {
          "args": {
            "threshold": 0.62
          }
        }
      }
    }
  })json";

  const ValidationReport val_report = validate_draft_json(kFullDraft);
  EXPECT_TRUE(val_report.ok());
  EXPECT_FALSE(val_report.has_warnings());

  const auto parsed1 = parse_draft(kFullDraft);
  ASSERT_TRUE(parsed1.has_value());
  EXPECT_TRUE(parsed1.value().warnings.empty());
  const DraftDocument& doc1 = parsed1.value().document;

  // Verify deduced AssetKind::vector & normalized '#badge' selector & json_arg_keys.
  ASSERT_TRUE(doc1.media->assets.count("inline_badge") == 1U);
  EXPECT_EQ(doc1.media->assets.at("inline_badge").kind, AssetKind::vector);
  const DraftClipParams& svg_cp = doc1.params->clip_params("v_sticker", "c_svg_gen");
  EXPECT_TRUE(svg_cp.vector_style.overrides.count("#badge") == 1U);
  const DraftClipParams& chart_cp = doc1.params->clip_params("v_chart", "c_chart");
  EXPECT_TRUE(chart_cp.json_arg_keys.count("series") == 1U);
  EXPECT_TRUE(chart_cp.json_arg_keys.count("config") == 1U);
  EXPECT_TRUE(chart_cp.json_arg_keys.count("title") == 0U);

  // Lossless deterministic round-trip (pretty & compact).
  const std::string serialized_pretty = serialize_draft(doc1, 2);
  const std::string serialized_compact = serialize_draft(doc1, -1);

  const ValidationReport roundtrip_val = validate_draft_json(serialized_pretty);
  EXPECT_TRUE(roundtrip_val.ok());
  EXPECT_FALSE(roundtrip_val.has_warnings());

  const auto parsed2 = parse_draft(serialized_pretty);
  const auto parsed3 = parse_draft(serialized_compact);
  ASSERT_TRUE(parsed2.has_value());
  ASSERT_TRUE(parsed3.has_value());
  EXPECT_TRUE(doc1 == parsed2.value().document);
  EXPECT_TRUE(doc1 == parsed3.value().document);
  EXPECT_EQ(diff_draft_level(doc1, parsed2.value().document), DraftChangeLevel::none);
  EXPECT_EQ(serialize_draft(parsed2.value().document, 2), serialized_pretty);

  // L1 changes: vector_style, clip args (including structured JSON), and sizing_mode.
  DraftDocument doc_l1 = doc1;
  auto next_params = std::make_shared<DraftParams>(*doc1.params);
  ASSERT_TRUE(apply_params_patch(
                  *next_params, *doc1.topology,
                  R"json({
                    "clips": {
                      "c_svg_gen": {
                        "sizing_mode": "fit_canvas",
                        "vector_style": {"trim_offset": 0.35, "overrides": {"#badge": null}}
                      },
                      "c_chart": {
                        "args": {
                          "series": {"type": "json", "value": [{"label": "Q4", "val": 210}]}
                        }
                      }
                    }
                  })json")
                  .ok());
  doc_l1.params = next_params;
  EXPECT_EQ(diff_draft_level(doc1, doc_l1), DraftChangeLevel::l1_params);
  EXPECT_TRUE(draft_audio_params_equal(doc1, doc_l1));
  EXPECT_TRUE(doc_l1.params->clip_params("v_sticker", "c_svg_gen").vector_style.overrides.empty());

  // L2 change: changing matte port on track.
  DraftDocument doc_l2 = doc1;
  auto next_topo = std::make_shared<DraftTopology>(*doc1.topology);
  auto& l2_matte = next_topo->tracks[1].matte;
  ASSERT_TRUE(l2_matte.has_value());
  if (l2_matte.has_value()) {
    l2_matte->port_name = "final";
  }
  doc_l2.topology = next_topo;
  EXPECT_EQ(diff_draft_level(doc1, doc_l2), DraftChangeLevel::l2_topology);

  // L3 change: modifying inline_effect Lua script.
  DraftDocument doc_l3 = doc1;
  auto next_media = std::make_shared<DraftMediaSpec>(*doc1.media);
  auto& l3_ifx = next_media->assets.at("chart_gen").inline_effect;
  ASSERT_TRUE(l3_ifx.has_value());
  if (l3_ifx.has_value()) {
    l3_ifx->lua =
        "function eval(sys, p) return svg.render('<svg viewBox=\"0 0 640 360\"><rect width=\"10\" height=\"10\"/></svg>') end";
  }
  doc_l3.media = next_media;
  EXPECT_EQ(diff_draft_level(doc1, doc_l3), DraftChangeLevel::l3_media);
}

TEST(GeneratorAndMultiOutletPlan, SniffSvgViewBoxSmartSizingModeAndL1RasterScaleHotRefresh) {
  // 1) Pure C++ sniff_svg_view_box coverage.
  const auto vb1 = sniff_svg_view_box(
      "<?xml version=\"1.0\"?><!-- comment --><svg xmlns=\"http://www.w3.org/2000/svg\" "
      "viewBox=\"0 0 420 180\"><path d=\"M0 0\"/></svg>");
  ASSERT_TRUE(vb1.has_value());
  EXPECT_EQ(vb1->width, 420U);
  EXPECT_EQ(vb1->height, 180U);

  const auto vb2 = sniff_svg_view_box("<svg viewbox='-10,-20, 256.4, 128.6'/>");
  ASSERT_TRUE(vb2.has_value());
  EXPECT_EQ(vb2->width, 256U);
  EXPECT_EQ(vb2->height, 129U);

  const auto vb3 = sniff_svg_view_box("<svg width=\"300px\" height=\"150\"></svg>");
  ASSERT_TRUE(vb3.has_value());
  EXPECT_EQ(vb3->width, 300U);
  EXPECT_EQ(vb3->height, 150U);

  EXPECT_FALSE(sniff_svg_view_box("<svg width=\"100%\" height=\"100%\"></svg>").has_value());
  EXPECT_FALSE(sniff_svg_view_box("<svg><rect width=\"50\" height=\"50\"/></svg>").has_value());

  // 2) Zero disk I/O compile_draft + smart default sizing_mode.
  constexpr std::string_view kGenDraft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "svg_with_vb": {
        "svg": "<svg viewBox=\"0 0 400 200\"><circle cx=\"200\" cy=\"100\" r=\"80\"/></svg>"
      },
      "svg_no_vb": {
        "svg": "<svg><rect width=\"100\" height=\"100\"/></svg>"
      },
      "ext_lot": {
        "kind": "vector",
        "path": "anims/sticker.lot"
      },
      "gen_sticker": {
        "kind": "inline_effect",
        "effect_kind": "generator",
        "view_box": [500, 250],
        "lua": "function eval(sys, p) return '<svg viewBox=\"0 0 500 250\"/>' end"
      },
      "gen_fullscreen": {
        "kind": "inline_effect",
        "effect_kind": "generator",
        "glsl": "vec4 effect_main(vec2 uv) { return vec4(uv, 0.5, 1.0); }"
      }
    },
    "tracks": [
      {
        "id": "v_bg",
        "kind": "video",
        "clips": [
          {"id": "c_full", "type": "generator", "asset": "gen_fullscreen", "timeline": {"start": 0, "end": 4000}}
        ]
      },
      {
        "id": "v_fg",
        "kind": "video",
        "clips": [
          {"id": "c_svg", "type": "generator", "asset": "svg_with_vb", "timeline": {"start": 0, "end": 4000}}
        ]
      },
      {
        "id": "v_aux",
        "kind": "video",
        "clips": [
          {"id": "c_novb", "type": "generator", "asset": "svg_no_vb", "timeline": {"start": 0, "end": 2000}},
          {"id": "c_lot", "type": "generator", "asset": "ext_lot", "timeline": {"start": 2000, "end": 3000}},
          {"id": "c_ifx_vb", "type": "generator", "asset": "gen_sticker", "timeline": {"start": 3000, "end": 4000}}
        ]
      }
    ],
    "params": {
      "clips": {
        "c_svg": {
          "scale": 1.0,
          "vector_style": {"trim_end": 0.25}
        }
      }
    }
  })json";

  const auto parsed = parse_draft(kGenDraft);
  ASSERT_TRUE(parsed.has_value());

  // RecordingAssetOpener rejects any media open(), proving zero AssetOpener I/O for inline & vector assets.
  RecordingAssetOpener strict_opener(/*allow_media=*/false);
  PathResolver paths("/virtual/root");
  DraftIdRegistry registry;
  const auto compiled = compile_draft(parsed.value().document, paths, strict_opener, &registry);
  ASSERT_TRUE(compiled.has_value());
  EXPECT_EQ(strict_opener.open_count(), std::size_t{0});
  EXPECT_TRUE(compiled.value().warnings.empty());

  const LoadResult& res = compiled.value();
  EXPECT_TRUE(res.asset_bindings.at(res.assets.at("gen_sticker")).is_inline_effect);
  EXPECT_TRUE(res.asset_bindings.at(res.assets.at("svg_with_vb")).is_inline_vector);

  const auto cid_full =
      registry.find_clip(DraftIdRegistry::make_clip_key({}, "v_bg", "c_full")).value_or(0);
  const auto cid_svg =
      registry.find_clip(DraftIdRegistry::make_clip_key({}, "v_fg", "c_svg")).value_or(0);
  const auto cid_novb =
      registry.find_clip(DraftIdRegistry::make_clip_key({}, "v_aux", "c_novb")).value_or(0);
  const auto cid_lot =
      registry.find_clip(DraftIdRegistry::make_clip_key({}, "v_aux", "c_lot")).value_or(0);
  const auto cid_ifx_vb =
      registry.find_clip(DraftIdRegistry::make_clip_key({}, "v_aux", "c_ifx_vb")).value_or(0);

  EXPECT_EQ(res.generator_clips.at(cid_full).default_sizing_mode, LayerSizingMode::fit_canvas);
  EXPECT_EQ(res.generator_clips.at(cid_svg).default_sizing_mode, LayerSizingMode::native_size);
  EXPECT_EQ(res.generator_clips.at(cid_novb).default_sizing_mode, LayerSizingMode::fit_canvas);
  EXPECT_EQ(res.generator_clips.at(cid_lot).default_sizing_mode, LayerSizingMode::native_size);
  EXPECT_EQ(res.generator_clips.at(cid_ifx_vb).default_sizing_mode, LayerSizingMode::native_size);

  // 3) CachedRenderPlanBuilder L1 hot-refresh of scale_x (1.0 -> 3.5), vector_style, and raster_scale.
  SequenceSpec spec = to_sequence_spec(res);
  // Test with canvas_scale = 1.0 (1280x720 physical == 1280x720 logical).
  auto spec_snap = std::make_shared<const SequenceSpec>(spec);

  CachedRenderPlanBuilder cache_builder;
  const RenderPlan plan_f0 = cache_builder.build(spec_snap, ms(500), &res.effect_params);
  ASSERT_TRUE(validate_render_plan(plan_f0));
  EXPECT_EQ(cache_builder.cache_misses(), std::uint64_t{1});
  EXPECT_EQ(cache_builder.cache_hits(), std::uint64_t{0});

  // GeneratorOp must NOT insert ColorNormalizeOp downstream.
  for (const RenderNode& n : plan_f0.nodes) {
    EXPECT_FALSE(std::holds_alternative<ColorNormalizeOp>(n.op));
  }
  const std::string dumped = dump_render_plan(plan_f0);
  EXPECT_TRUE(dumped.find("Generator(clip=") != std::string::npos);

  // Hot-update L1 params: scale_x = 3.5, trim_end = 0.8 -> must hit template cache!
  DraftDocument hot_doc = parsed.value().document;
  auto hot_draft_params = std::make_shared<DraftParams>(*hot_doc.params);
  ASSERT_TRUE(apply_params_patch(
                  *hot_draft_params, *hot_doc.topology,
                  R"json({"clips": {"c_svg": {"scale_x": 3.5, "vector_style": {"trim_end": 0.8}}}})json")
                  .ok());
  hot_doc.params = hot_draft_params;
  const EffectParams hot_ep = build_effect_params(hot_doc, registry);

  const RenderPlan plan_f1 = cache_builder.build(spec_snap, ms(1000), &hot_ep);
  ASSERT_TRUE(validate_render_plan(plan_f1));
  EXPECT_EQ(cache_builder.cache_misses(), std::uint64_t{1});
  EXPECT_EQ(cache_builder.cache_hits(), std::uint64_t{1});

  const GeneratorOp* svg_gen = nullptr;
  const GeneratorOp* full_gen = nullptr;
  const CompositorOp* root_comp = std::get_if<CompositorOp>(&plan_f1.nodes[plan_f1.root].op);
  ASSERT_TRUE(root_comp != nullptr);
  for (const RenderNode& n : plan_f1.nodes) {
    if (const auto* g = std::get_if<GeneratorOp>(&n.op)) {
      if (g->clip_id == cid_svg) svg_gen = g;
      if (g->clip_id == cid_full) full_gen = g;
    }
  }
  ASSERT_TRUE(svg_gen != nullptr);
  ASSERT_TRUE(full_gen != nullptr);
  EXPECT_EQ(svg_gen->sizing_mode, LayerSizingMode::native_size);
  EXPECT_NEAR(svg_gen->raster_scale, 3.5, 1e-6);
  EXPECT_NEAR(svg_gen->progress, 0.25F, 1e-5F);
  EXPECT_NEAR(svg_gen->vector_style.trim_end, 0.8, 1e-6);
  EXPECT_EQ(full_gen->sizing_mode, LayerSizingMode::fit_canvas);
  EXPECT_NEAR(full_gen->raster_scale, 1.0, 1e-6);

  const CompositorLayerDesc* svg_layer = nullptr;
  for (const CompositorLayerDesc& ld : root_comp->layers) {
    if (ld.clip == cid_svg) svg_layer = &ld;
  }
  ASSERT_TRUE(svg_layer != nullptr);
  EXPECT_EQ(svg_layer->sizing_mode, LayerSizingMode::native_size);
  EXPECT_NEAR(svg_layer->tex_scale, 3.5, 1e-6);
  EXPECT_NEAR(svg_layer->transform.scale_x, 3.5, 1e-6);

  // Also test half-res preview (canvas_scale = 0.5): raster_scale = 3.5 * 0.5 = 1.75, tex_scale = 3.5.
  SequenceSpec half_spec = spec;
  half_spec.canvas_width = 640;
  half_spec.canvas_height = 360;
  auto half_snap = std::make_shared<const SequenceSpec>(half_spec);
  CachedRenderPlanBuilder half_cache;
  (void)half_cache.build(half_snap, ms(500), &res.effect_params);
  const RenderPlan half_plan = half_cache.build(half_snap, ms(1000), &hot_ep);
  EXPECT_EQ(half_cache.cache_hits(), std::uint64_t{1});
  for (const RenderNode& n : half_plan.nodes) {
    if (const auto* g = std::get_if<GeneratorOp>(&n.op); g != nullptr && g->clip_id == cid_svg) {
      EXPECT_NEAR(g->raster_scale, 3.5 * 0.5, 1e-6);
    }
  }
}

TEST(GeneratorAndMultiOutletPlan, SingleEvaluationMultiOutletEffectMemoizationAcrossTrackOrders) {
  auto build_matte_draft = [](bool v2_before_v1, bool v1_is_guide) -> std::string {
    const std::string v1_track = std::string(R"json({
      "id": "v1",
      "kind": "video",
      "guide": )json") + (v1_is_guide ? "true" : "false") +
                                 R"json(,
      "clips": [
        {
          "id": "c1",
          "type": "video",
          "asset": "vid_a",
          "timeline": {"start": 0, "end": 3000},
          "source": {"in": 0},
          "effects": [{"id": "fx_matte", "asset": "keyer_inline"}]
        }
      ]
    })json";

    const std::string v2_track = R"json({
      "id": "v2",
      "kind": "video",
      "matte": {"from_effect": "fx_matte", "port": "mask", "mode": "alpha"},
      "clips": [
        {
          "id": "c2",
          "type": "video",
          "asset": "vid_b",
          "timeline": {"start": 0, "end": 4000},
          "source": {"in": 0}
        }
      ]
    })json";

    return std::string(R"json({
      "version": 1,
      "canvas": {"width": 1280, "height": 720},
      "assets": {
        "vid_a": "media/a.mp4",
        "vid_b": "media/b.mp4",
        "keyer_inline": {
          "kind": "inline_effect",
          "effect_kind": "filter",
          "outputs": ["final", "mask"],
          "glsl": "vec4 effect_main(vec2 uv) { return texture(u_input_a, uv); }"
        }
      },
      "tracks": [)json") +
           (v2_before_v1 ? (v2_track + "," + v1_track) : (v1_track + "," + v2_track)) + "]}";
  };

  struct CaseConfig {
    bool v2_before_v1;
    bool v1_is_guide;
  };
  const std::vector<CaseConfig> cases = {
      {false, false},  // v2 after v1
      {true, false},   // v2 before v1 (forward cross-track effect reference!)
      {false, true},   // v1 is guide: true (hidden matte producer)
      {true, true},    // v2 before guide v1
  };

  for (const CaseConfig& cfg : cases) {
    const std::string draft_json = build_matte_draft(cfg.v2_before_v1, cfg.v1_is_guide);
    const ValidationReport val_rep = validate_draft_json(draft_json);
    ASSERT_TRUE(val_rep.ok());

    RecordingAssetOpener opener(/*allow_media=*/true);
    PathResolver paths("/root");
    DraftIdRegistry registry;
    const auto loaded = load_draft(draft_json, paths, opener, &registry);
    ASSERT_TRUE(loaded.has_value());

    const EffectId fx_matte_id = loaded.value().effect_ids.at("fx_matte");
    const SequenceSpec spec = to_sequence_spec(loaded.value());
    const RenderPlan plan = build_render_plan(spec, ms(1500), &loaded.value().effect_params);
    ASSERT_TRUE(validate_render_plan(plan));

    // Verify strictly 1 EffectOp(fx_matte) node in the entire DAG!
    std::vector<NodeId> fx_nodes;
    const RenderNode* mask_node = nullptr;
    for (const RenderNode& node : plan.nodes) {
      if (const auto* fx = std::get_if<EffectOp>(&node.op);
          fx != nullptr && fx->instance_id == fx_matte_id) {
        fx_nodes.push_back(node.id);
        EXPECT_EQ(node.output_count, PortIndex{2});
      }
      if (std::holds_alternative<MaskApplyOp>(node.op)) {
        mask_node = &node;
      }
    }
    ASSERT_EQ(fx_nodes.size(), std::size_t{1});
    ASSERT_TRUE(mask_node != nullptr);
    ASSERT_EQ(mask_node->inputs.size(), std::size_t{2});
    const NodeId shared_fx_node = fx_nodes[0];
    EXPECT_EQ(mask_node->inputs[1], (PortRef{shared_fx_node, 1}));

    const RenderNode& root_node = plan.nodes[plan.root];
    ASSERT_TRUE(std::holds_alternative<CompositorOp>(root_node.op));
    if (!cfg.v1_is_guide) {
      // Main track v1 consumes port 0 of the EXACT SAME NodeId!
      EXPECT_EQ(root_node.inputs.size(), std::size_t{2});
      const bool consumes_port_0 = std::any_of(
          root_node.inputs.begin(), root_node.inputs.end(),
          [shared_fx_node](const PortRef& ref) { return ref == PortRef{shared_fx_node, 0}; });
      EXPECT_TRUE(consumes_port_0);
    } else {
      // Guide track v1 is not directly composited, only its port 1 feeds MaskApplyOp.
      EXPECT_EQ(root_node.inputs.size(), std::size_t{1});
    }

    // Execute RenderPlan on multi-threaded executor and assert fx_matte evaluates strictly ONCE!
    FrameBufferPool pool(byte_buffer_traits(sizeof(std::uint32_t)), 16);
    ThreadPoolExecutor pool_exec(4);

    class CountingMultiOutletEvaluator final : public IRenderNodeEvaluator {
     public:
      CountingMultiOutletEvaluator(Executor& exec, FrameBufferPool& buf_pool, EffectId target_fx)
          : exec_(exec), pool_(buf_pool), target_fx_(target_fx) {}

      Executor& executor_for(const RenderNode&) noexcept override { return exec_; }

      Task<NodeOutputs> evaluate(const RenderNode& node,
                                 const std::vector<EvaluatedInput>& inputs,
                                 const VideoToken&) override {
        if (const auto* dec = std::get_if<ClipDecodeOp>(&node.op)) {
          co_return NodeOutputs::single(
              make_tagged_frame(pool_, static_cast<std::uint32_t>(dec->clip_id * 10U)));
        }
        if (std::holds_alternative<ColorNormalizeOp>(node.op)) {
          co_return NodeOutputs::single(inputs[0].frame);
        }
        if (const auto* fx = std::get_if<EffectOp>(&node.op)) {
          if (fx->instance_id == target_fx_) {
            std::lock_guard<std::mutex> lock(stats_mutex_);
            ++fx_eval_count_;
          }
          const std::uint32_t in_tag = read_tag(inputs[0].frame);
          std::vector<FrameRef> ports;
          ports.push_back(make_tagged_frame(pool_, in_tag + 1000U));  // port 0: "final"
          ports.push_back(make_tagged_frame(pool_, in_tag + 2000U));  // port 1: "mask"
          co_return NodeOutputs::multi(std::move(ports));
        }
        if (std::holds_alternative<MaskApplyOp>(node.op)) {
          const std::uint32_t content_tag = read_tag(inputs[0].frame);
          const std::uint32_t matte_tag = inputs.size() > 1U ? read_tag(inputs[1].frame) : 0U;
          {
            std::lock_guard<std::mutex> lock(stats_mutex_);
            observed_matte_port_tag_ = matte_tag;
          }
          co_return NodeOutputs::single(make_tagged_frame(pool_, content_tag * 100U + matte_tag));
        }
        if (std::holds_alternative<CompositorOp>(node.op)) {
          std::uint32_t sum = 0U;
          for (const EvaluatedInput& in : inputs) {
            sum += read_tag(in.frame);
          }
          co_return NodeOutputs::single(make_tagged_frame(pool_, sum));
        }
        co_return NodeOutputs::failed(ExecError::invalid_state);
      }

      std::uint32_t fx_eval_count() const {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        return fx_eval_count_;
      }

      std::uint32_t observed_matte_port_tag() const {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        return observed_matte_port_tag_;
      }

     private:
      Executor& exec_;
      FrameBufferPool& pool_;
      EffectId target_fx_ = 0;
      mutable std::mutex stats_mutex_;
      std::uint32_t fx_eval_count_ = 0U;
      std::uint32_t observed_matte_port_tag_ = 0U;
    };

    CountingMultiOutletEvaluator evaluator(pool_exec, pool, fx_matte_id);
    VideoToken token{};
    token.timeline_ts = ms(1500);
    const VideoResult exec_res =
        sync_wait(execute_render_plan(plan, token, evaluator, pool_exec));
    ASSERT_EQ(exec_res.status, ExecStatus::ok);
    EXPECT_EQ(evaluator.fx_eval_count(), 1U);

    const ClipId c1_id =
        registry.find_clip(DraftIdRegistry::make_clip_key({}, "v1", "c1")).value_or(0);
    const ClipId c2_id =
        registry.find_clip(DraftIdRegistry::make_clip_key({}, "v2", "c2")).value_or(0);
    const std::uint32_t expected_port0 = static_cast<std::uint32_t>(c1_id * 10U + 1000U);
    const std::uint32_t expected_port1 = static_cast<std::uint32_t>(c1_id * 10U + 2000U);
    const std::uint32_t expected_masked_v2 =
        static_cast<std::uint32_t>((c2_id * 10U) * 100U + expected_port1);

    EXPECT_EQ(evaluator.observed_matte_port_tag(), expected_port1);
    const std::uint32_t expected_root =
        cfg.v1_is_guide ? expected_masked_v2 : (expected_port0 + expected_masked_v2);
    EXPECT_EQ(read_tag(exec_res.frame), expected_root);

    // At t = 3500ms, c1 [0, 3000) is inactive while c2 [0, 4000) is active:
    // MaskApplyOp must safely degrade to 1 input {layer_out}.
    const RenderPlan inactive_matte_plan =
        build_render_plan(spec, ms(3500), &loaded.value().effect_params);
    ASSERT_TRUE(validate_render_plan(inactive_matte_plan));
    for (const RenderNode& node : inactive_matte_plan.nodes) {
      if (std::holds_alternative<MaskApplyOp>(node.op)) {
        EXPECT_EQ(node.inputs.size(), std::size_t{1});
      }
    }
  }
}

TEST(GeneratorAndMultiOutletPlan, MultiOutletGeneratorTrackMatteSharesSingleGeneratorNode) {
  constexpr std::string_view kDualOutletGeneratorDraft = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "bg_vid": "media/bg.mp4",
      "badge_gen": {
        "kind": "inline_effect",
        "effect_kind": "generator",
        "view_box": [320, 120],
        "outputs": ["final", "mask"],
        "lua": "function eval(sys, p) return { passes = {}, exports = { final = 'final', mask = 'final' } } end"
      }
    },
    "tracks": [
      {
        "id": "v_masked_bg",
        "kind": "video",
        "matte": {"track": "v_badge", "port": "mask", "mode": "alpha"},
        "clips": [
          {"id": "c_bg", "type": "video", "asset": "bg_vid", "timeline": {"start": 0, "end": 3000}, "source": {"in": 0}}
        ]
      },
      {
        "id": "v_badge",
        "kind": "video",
        "clips": [
          {"id": "c_badge", "type": "generator", "asset": "badge_gen", "timeline": {"start": 0, "end": 3000}}
        ]
      }
    ]
  })json";

  ASSERT_TRUE(validate_draft_json(kDualOutletGeneratorDraft).ok());
  RecordingAssetOpener opener(/*allow_media=*/true);
  PathResolver paths("/root");
  DraftIdRegistry registry;
  const auto loaded = load_draft(kDualOutletGeneratorDraft, paths, opener, &registry);
  ASSERT_TRUE(loaded.has_value());

  const SequenceSpec spec = to_sequence_spec(loaded.value());
  const RenderPlan plan = build_render_plan(spec, ms(1000), &loaded.value().effect_params);
  ASSERT_TRUE(validate_render_plan(plan));

  std::vector<NodeId> gen_nodes;
  const RenderNode* mask_node = nullptr;
  for (const RenderNode& n : plan.nodes) {
    if (std::holds_alternative<GeneratorOp>(n.op)) {
      gen_nodes.push_back(n.id);
      EXPECT_EQ(n.output_count, PortIndex{2});
    }
    if (std::holds_alternative<MaskApplyOp>(n.op)) {
      mask_node = &n;
    }
  }
  ASSERT_EQ(gen_nodes.size(), std::size_t{1});
  ASSERT_TRUE(mask_node != nullptr);
  ASSERT_EQ(mask_node->inputs.size(), std::size_t{2});
  EXPECT_EQ(mask_node->inputs[1], (PortRef{gen_nodes[0], 1}));

  const RenderNode& root_node = plan.nodes[plan.root];
  EXPECT_TRUE(std::any_of(root_node.inputs.begin(), root_node.inputs.end(),
                          [gid = gen_nodes[0]](const PortRef& r) { return r == PortRef{gid, 0}; }));
}

TEST(GeneratorAndMultiOutletPlan, ValidatorCatchesCyclesBadPortsMisplacedL1FieldsAndTypeMismatches) {
  // 1) Self cycle via from_effect (track referencing an effect on itself).
  constexpr std::string_view kSelfFxCycle = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "a1": "media/a.mp4",
      "k1": {"kind": "inline_effect", "effect_kind": "filter", "outputs": ["final", "mask"], "glsl": "vec4 effect_main(vec2 uv){return vec4(1.0);}"}
    },
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "matte": {"from_effect": "fx_self", "port": "mask"},
        "clips": [
          {"id": "c1", "type": "video", "asset": "a1", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}, "effects": [{"id": "fx_self", "asset": "k1"}]}
        ]
      }
    ]
  })json";
  const ValidationReport rep_self = validate_draft_json(kSelfFxCycle);
  EXPECT_FALSE(rep_self.ok());
  EXPECT_TRUE(has_issue(rep_self, ValidationSeverity::error, "MATTE_DEPENDENCY_CYCLE",
                        "/tracks/0/matte/from_effect"));

  // 2) Mixed cross-track cycle: vA -> from_effect(fx_on_vB) AND vB -> track(vA).
  constexpr std::string_view kMixedCycle = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "a1": "media/a.mp4",
      "k1": {"kind": "inline_effect", "effect_kind": "filter", "outputs": ["final", "mask"], "glsl": "vec4 effect_main(vec2 uv){return vec4(1.0);}"}
    },
    "tracks": [
      {
        "id": "vA",
        "kind": "video",
        "matte": {"from_effect": "fx_on_B", "port": "mask"},
        "clips": [
          {"id": "cA", "type": "video", "asset": "a1", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}}
        ]
      },
      {
        "id": "vB",
        "kind": "video",
        "matte": {"track": "vA"},
        "clips": [
          {"id": "cB", "type": "video", "asset": "a1", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}, "effects": [{"id": "fx_on_B", "asset": "k1"}]}
        ]
      }
    ]
  })json";
  const ValidationReport rep_mixed = validate_draft_json(kMixedCycle);
  EXPECT_FALSE(rep_mixed.ok());
  EXPECT_TRUE(has_issue(rep_mixed, ValidationSeverity::error, "MATTE_DEPENDENCY_CYCLE"));

  // 3) Unknown port name, out-of-bounds integer port, dangling from_effect, and conflicting matte fields.
  constexpr std::string_view kBadMattePorts = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "a1": "media/a.mp4",
      "k1": {"kind": "inline_effect", "effect_kind": "filter", "outputs": ["final", "mask"], "glsl": "vec4 effect_main(vec2 uv){return vec4(1.0);}"}
    },
    "tracks": [
      {
        "id": "v_src",
        "kind": "video",
        "clips": [
          {"id": "c_src", "type": "video", "asset": "a1", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}, "effects": [{"id": "fx_k", "asset": "k1"}]}
        ]
      },
      {
        "id": "v_bad_name",
        "kind": "video",
        "matte": {"from_effect": "fx_k", "port": "unknown_port"},
        "clips": [{"id": "c1", "type": "video", "asset": "a1", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}}]
      },
      {
        "id": "v_bad_idx",
        "kind": "video",
        "matte": {"from_effect": "fx_k", "port": 2},
        "clips": [{"id": "c2", "type": "video", "asset": "a1", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}}]
      },
      {
        "id": "v_dangling_fx",
        "kind": "video",
        "matte": {"from_effect": "fx_ghost"},
        "clips": [{"id": "c3", "type": "video", "asset": "a1", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}}]
      },
      {
        "id": "v_both_matte",
        "kind": "video",
        "matte": {"track": "v_src", "from_effect": "fx_k"},
        "clips": [{"id": "c4", "type": "video", "asset": "a1", "timeline": {"start": 0, "end": 1000}, "source": {"in": 0}}]
      }
    ]
  })json";
  const ValidationReport rep_ports = validate_draft_json(kBadMattePorts);
  EXPECT_FALSE(rep_ports.ok());
  EXPECT_TRUE(has_issue(rep_ports, ValidationSeverity::error, "UNKNOWN_MATTE_PORT",
                        "/tracks/1/matte/port"));
  EXPECT_TRUE(has_issue(rep_ports, ValidationSeverity::error, "INVALID_MATTE_PORT",
                        "/tracks/2/matte/port"));
  EXPECT_TRUE(has_issue(rep_ports, ValidationSeverity::error, "DANGLING_MATTE_EFFECT",
                        "/tracks/3/matte/from_effect"));
  EXPECT_TRUE(
      has_issue(rep_ports, ValidationSeverity::error, "INVALID_MATTE_FIELD", "/tracks/4/matte"));

  // 4) MISMATCHED_EFFECT_KIND, misplaced L1 fields on L2 clip, NON_ANIMATABLE_JSON_PARAM, and schema check.
  constexpr std::string_view kBadKindsAndParams = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "a1": "media/a.mp4",
      "flt_only": {
        "kind": "inline_effect",
        "effect_kind": "filter",
        "glsl": "vec4 effect_main(vec2 uv){return vec4(1.0);}"
      },
      "gen_only": {
        "kind": "inline_effect",
        "effect_kind": "generator",
        "params": [
          {"name": "count", "type": "i64", "default": 5},
          {"name": "data", "type": "json", "default": []}
        ],
        "lua": "function eval(sys, p) return '<svg viewBox=\"0 0 100 100\"/>' end"
      }
    },
    "tracks": [
      {
        "id": "v1",
        "kind": "video",
        "clips": [
          {
            "id": "c_misbound_gen",
            "type": "generator",
            "asset": "flt_only",
            "timeline": {"start": 0, "end": 1000}
          },
          {
            "id": "c_valid_gen",
            "type": "generator",
            "asset": "gen_only",
            "vector_style": {"trim_end": 0.5},
            "args": {"count": 3},
            "sizing_mode": "native_size",
            "timeline": {"start": 1000, "end": 2000},
            "effects": [{"id": "fx_bad_kind", "asset": "gen_only"}]
          }
        ]
      }
    ],
    "params": {
      "clips": {
        "c_valid_gen": {
          "args": {
            "count": "not_an_integer",
            "data": {"type": "json", "keyframes": [{"t": 0, "v": 1}]},
            "undeclared_arg": 1.0
          }
        }
      }
    }
  })json";
  const ValidationReport rep_kinds = validate_draft_json(kBadKindsAndParams);
  EXPECT_FALSE(rep_kinds.ok());
  EXPECT_TRUE(has_issue(rep_kinds, ValidationSeverity::error, "MISMATCHED_EFFECT_KIND",
                        "/tracks/0/clips/0/asset"));
  EXPECT_TRUE(has_issue(rep_kinds, ValidationSeverity::error, "MISMATCHED_EFFECT_KIND",
                        "/tracks/0/clips/1/effects/0/asset"));
  EXPECT_TRUE(has_issue(rep_kinds, ValidationSeverity::error, "UNKNOWN_FIELD",
                        "/tracks/0/clips/1/vector_style"));
  EXPECT_TRUE(
      has_issue(rep_kinds, ValidationSeverity::error, "UNKNOWN_FIELD", "/tracks/0/clips/1/args"));
  EXPECT_TRUE(has_issue(rep_kinds, ValidationSeverity::error, "UNKNOWN_FIELD",
                        "/tracks/0/clips/1/sizing_mode"));
  EXPECT_TRUE(has_issue(rep_kinds, ValidationSeverity::error, "MISMATCHED_EFFECT_PARAM_TYPE",
                        "/params/clips/c_valid_gen/args/count"));
  EXPECT_TRUE(has_issue(rep_kinds, ValidationSeverity::error, "NON_ANIMATABLE_JSON_PARAM",
                        "/params/clips/c_valid_gen/args/data/keyframes"));
  EXPECT_TRUE(has_issue(rep_kinds, ValidationSeverity::warning, "UNKNOWN_EFFECT_PARAM",
                        "/params/clips/c_valid_gen/args/undeclared_arg"));

  for (const ValidationIssue& issue : rep_kinds.issues) {
    if (issue.path == "/tracks/0/clips/1/vector_style") {
      EXPECT_TRUE(
          issue.hint.find("Move 'vector_style' to '/params/clips/c_valid_gen/vector_style'") !=
          std::string::npos);
    }
  }
}
