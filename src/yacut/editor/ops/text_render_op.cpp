// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "yacut/core/platform_profile.hpp"
#include "yacut/editor/ops/ops.hpp"
#include "yacut/editor/subtitle_overlay_renderer.hpp"
#include "yacut/text/text_animator.hpp"
#include "yacut/text/text_layout.hpp"
#include "yacut/text/text_rasterizer.hpp"

namespace yacut::editor {
namespace {

core::FrameRef wrap_text_image_pixels(std::shared_ptr<const text::RasterizedTextImage> image) {
  if (!image || image->pixels.empty()) {
    return {};
  }
  const std::size_t byte_count = image->pixels.size();
  auto* ptr = const_cast<std::uint8_t*>(image->pixels.data());
  core::BufferTraits traits;
  traits.payload_size = byte_count;
  traits.create = [ptr]() -> void* { return ptr; };
  traits.destroy = [keep_alive = std::move(image)](void*) mutable { keep_alive.reset(); };
  core::FrameBufferPool one_shot(std::move(traits), /*max_cached=*/0U);
  return core::FrameRef(one_shot.acquire());
}

core::LayerCrop compute_content_rect(const text::RasterizedTextImage& img) noexcept {
  core::LayerCrop rect{};
  if (img.width <= 0 || img.height <= 0 || img.content_width <= 0 || img.content_height <= 0) {
    return rect;
  }
  const double w = static_cast<double>(img.width);
  const double h = static_cast<double>(img.height);
  const double left = std::clamp(static_cast<double>(img.content_offset_x) / w, 0.0, 0.99);
  const double top = std::clamp(static_cast<double>(img.content_offset_y) / h, 0.0, 0.99);
  const double right =
      std::clamp(static_cast<double>(img.width - img.content_offset_x - img.content_width) / w,
                 0.0, 0.99);
  const double bottom =
      std::clamp(static_cast<double>(img.height - img.content_offset_y - img.content_height) / h,
                 0.0, 0.99);
  if (left + right < 1.0 && top + bottom < 1.0) {
    rect.left = left;
    rect.top = top;
    rect.right = right;
    rect.bottom = bottom;
  }
  return rect;
}

std::int32_t max_text_texture_dim(OpContext& ctx) noexcept {
  std::int32_t limit = core::memory_profile() == core::MemoryProfile::desktop ? 8192 : 4096;
  if (auto* comp = ctx.renderer.compositor_renderer(); comp != nullptr) {
    const hal::RendererCapabilities caps = comp->query_capabilities();
    if (caps.max_texture_width > 0U && caps.max_texture_height > 0U) {
      const auto gpu_max = static_cast<std::int32_t>(
          std::min(caps.max_texture_width, caps.max_texture_height));
      limit = std::min(limit, gpu_max);
    }
  }
  return std::max<std::int32_t>(64, limit);
}

bool is_animation_identity(const text::EvaluatedTextAnimation& anim) noexcept {
  if (!anim.karaoke_rects.empty()) {
    return false;
  }
  for (const auto& st : anim.units) {
    if (std::abs(st.offset_x) > 1e-3F || std::abs(st.offset_y) > 1e-3F ||
        std::abs(st.scale_x - 1.0F) > 1e-3F || std::abs(st.scale_y - 1.0F) > 1e-3F ||
        std::abs(st.rotation_deg) > 1e-3F || std::abs(st.opacity - 1.0F) > 1e-3F ||
        st.color_override.has_value()) {
      return false;
    }
  }
  return true;
}

}  // namespace

// TextRenderOp：在 clip_io_exec(clip_id) 上执行阶段 1 轨道文字排版与 4-Pass CPU 光栅化，
// 产出 Straight-Alpha sRGB8+A 的 DynamicDecodedPacket（支持 Multi-Outlet 端口 0..k）。
core::Task<core::NodeOutputs> eval_text_render(OpContext& ctx, const core::TextRenderOp& op,
                                               std::span<const core::EvaluatedInput>,
                                               const core::VideoToken& token) {
  if (token.cancelled()) {
    co_return core::NodeOutputs::cancelled();
  }

  const auto snap = ctx.runtime.text_snapshot.acquire();
  if (!snap) {
    co_return core::NodeOutputs::no_material();
  }
  const auto it = snap->text_clips.find(op.clip_id);
  if (it == snap->text_clips.end()) {
    co_return core::NodeOutputs::no_material();
  }
  const TextClipRuntimeData& clip_data = it->second;
  if (clip_data.style.text.empty()) {
    co_return core::NodeOutputs::no_material();
  }

  const double local_ms = static_cast<double>(op.local_ts.count()) / 1'000'000.0;
  const double duration_ms =
      std::max(1.0, static_cast<double>((clip_data.timeline_end - clip_data.timeline_start).count()) /
                        1'000'000.0);
  const float logical_w = static_cast<float>(
      op.logical_canvas_width > 0U ? op.logical_canvas_width
                                   : (op.canvas_width > 0U ? op.canvas_width : 1280U));
  const float logical_h = static_cast<float>(
      op.logical_canvas_height > 0U ? op.logical_canvas_height
                                    : (op.canvas_height > 0U ? op.canvas_height : 720U));
  const float max_w =
      clip_data.style.box_width > 0.0 ? static_cast<float>(clip_data.style.box_width * logical_w)
                                      : 0.0F;
  const float max_h =
      clip_data.style.box_height > 0.0 ? static_cast<float>(clip_data.style.box_height * logical_h)
                                       : 0.0F;

  const text::TextLayoutStyle layout_style =
      to_text_layout_style(clip_data.style, local_ms, max_w, max_h);
  const std::vector<text::TextSpanOverride> span_overrides =
      to_text_span_overrides(clip_data.spans,
                             op.span_effect_outlets.empty() ? nullptr : &op.span_effect_outlets);
  const std::uint64_t layout_key =
      hash_text_layout_key(snap->generation, clip_data.style.text, layout_style, span_overrides);

  std::shared_ptr<const text::CachedTextLayout> layout = ctx.text_layout_cache().find(layout_key);
  if (!layout) {
    if (token.cancelled()) {
      co_return core::NodeOutputs::cancelled();
    }
    const text::FontRegistrySnapshot fonts = ctx.font_snapshot();
    layout = std::make_shared<text::CachedTextLayout>(
        text::layout_text(clip_data.style.text, layout_style, span_overrides, fonts));
    ctx.text_layout_cache().put(layout_key, layout);
  }
  if (token.cancelled()) {
    co_return core::NodeOutputs::cancelled();
  }

  const bool has_anim = !clip_data.style.animators.empty() || !clip_data.words.empty();
  text::AnimBoundsPadding extra_padding{};
  std::optional<text::EvaluatedTextAnimation> evaluated_anim;
  if (has_anim) {
    const auto anim_specs =
        to_text_animator_specs(clip_data.style.animators, static_cast<std::uint64_t>(op.clip_id));
    const auto timed_words = to_timed_word_ranges(clip_data.words, layout->codepoints);
    extra_padding = text::compute_anim_padding(*layout, anim_specs);
    evaluated_anim = text::evaluate_text_animation(*layout, layout_style.align, anim_specs,
                                                   timed_words, local_ms, duration_ms);
  }

  const core::PortIndex out_count = std::max<core::PortIndex>(1U, op.output_count);
  const std::int32_t max_tex_dim = max_text_texture_dim(ctx);
  const float raster_scale = static_cast<float>(std::max(0.05, op.raster_scale));

  std::vector<core::FrameRef> outputs;
  outputs.reserve(out_count);
  bool recorded_content_rect = false;

  for (core::PortIndex port = 0; port < out_count; ++port) {
    if (token.cancelled()) {
      co_return core::NodeOutputs::cancelled();
    }
    text::TextRasterOptions raster_opts;
    raster_opts.raster_scale = raster_scale;
    raster_opts.pixel_format = text::TextPixelFormat::straight_rgba8;
    raster_opts.dynamic_font_size = !clip_data.style.font_size.is_constant();
    if (out_count > 1U) {
      raster_opts.filter_effect_port = port;
    }
    raster_opts.extra_padding = extra_padding;
    raster_opts.max_texture_dim = max_tex_dim;

    std::shared_ptr<const text::RasterizedTextImage> image;
    const bool anim_is_static =
        !has_anim || !evaluated_anim.has_value() || is_animation_identity(*evaluated_anim);
    if (anim_is_static) {
      const std::uint64_t rkey =
          hash_text_raster_key(layout_key, raster_opts.raster_scale, raster_opts.pixel_format,
                               static_cast<std::uint8_t>(out_count > 1U ? (port + 1U) : 0U),
                               raster_opts.extra_padding, raster_opts.max_texture_dim);
      image = ctx.text_raster_cache().find(rkey);
      if (!image) {
        image = std::make_shared<text::RasterizedTextImage>(
            text::rasterize_text(*layout, layout_style, raster_opts, nullptr,
                                 &ctx.glyph_bitmap_cache()));
        ctx.text_raster_cache().put(rkey, image);
      }
    } else {
      image = std::make_shared<text::RasterizedTextImage>(
          text::rasterize_text(*layout, layout_style, raster_opts,
                               evaluated_anim ? &*evaluated_anim : nullptr,
                               &ctx.glyph_bitmap_cache()));
    }

    if (!image || image->width <= 0 || image->height <= 0 || image->pixels.empty()) {
      co_return core::NodeOutputs::no_material();
    }

    if (!recorded_content_rect) {
      ctx.set_text_content_rect(op.clip_id, compute_content_rect(*image));
      recorded_content_rect = true;
    }

    core::BufferHandle pkt_h = ctx.packet_pool.acquire();
    if (!pkt_h.valid()) {
      co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
    }
    auto* pkt = pkt_h.as<DynamicDecodedPacket>();
    pkt->raw_frame = wrap_text_image_pixels(image);
    pkt->kind = hal::TextureKind::cpu_buffer;
    pkt->layout = hal::PixelFormat::rgba8;
    pkt->width = static_cast<std::uint32_t>(image->width);
    pkt->height = static_cast<std::uint32_t>(image->height);
    pkt->color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
                                hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                hal::BitDepth::bit8, hal::AlphaMode::straight};
    pkt->hdr_metadata.reset();
    pkt->rotation_cw = 0;
    pkt->flip_horizontal = false;
    pkt->sar_scale_x = 1.0;
    pkt->sar_scale_y = 1.0;
    outputs.emplace_back(std::move(pkt_h));
  }

  if (outputs.size() == 1U) {
    co_return core::NodeOutputs::single(std::move(outputs[0]));
  }
  co_return core::NodeOutputs::multi(std::move(outputs));
}

}  // namespace yacut::editor
