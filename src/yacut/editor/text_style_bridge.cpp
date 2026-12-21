// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/subtitle_overlay_renderer.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

#include "yacut/text/utf_utils.hpp"

namespace yacut::editor {
namespace {

constexpr std::uint64_t kFnvOffset = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

void fnv_mix(std::uint64_t& h, std::uint64_t v) noexcept {
  h ^= v;
  h *= kFnvPrime;
}

void fnv_mix_bytes(std::uint64_t& h, const void* data, std::size_t n) noexcept {
  const auto* p = static_cast<const std::uint8_t*>(data);
  for (std::size_t i = 0; i < n; ++i) {
    h ^= static_cast<std::uint64_t>(p[i]);
    h *= kFnvPrime;
  }
}

void fnv_mix_float(std::uint64_t& h, float v) noexcept {
  std::uint32_t bits = 0;
  std::memcpy(&bits, &v, sizeof(bits));
  fnv_mix(h, bits);
}

void fnv_mix_str(std::uint64_t& h, std::string_view s) noexcept {
  fnv_mix(h, s.size());
  fnv_mix_bytes(h, s.data(), s.size());
}

void fnv_mix_color(std::uint64_t& h, text::RgbaColor c) noexcept {
  const std::uint32_t packed = (static_cast<std::uint32_t>(c.r) << 24U) |
                               (static_cast<std::uint32_t>(c.g) << 16U) |
                               (static_cast<std::uint32_t>(c.b) << 8U) |
                               static_cast<std::uint32_t>(c.a);
  fnv_mix(h, packed);
}

text::TextAlignMode map_align(draft::TextAlign a) noexcept {
  switch (a) {
    case draft::TextAlign::left:
      return text::TextAlignMode::left;
    case draft::TextAlign::right:
      return text::TextAlignMode::right;
    case draft::TextAlign::center:
      return text::TextAlignMode::center;
  }
  return text::TextAlignMode::center;
}

text::TextWrapMode map_wrap(draft::TextWrapMode w) noexcept {
  return w == draft::TextWrapMode::no_wrap ? text::TextWrapMode::no_wrap
                                           : text::TextWrapMode::auto_wrap;
}

text::TextOverflowMode map_overflow(draft::TextOverflow o) noexcept {
  switch (o) {
    case draft::TextOverflow::clip:
      return text::TextOverflowMode::clip;
    case draft::TextOverflow::shrink_to_fit:
      return text::TextOverflowMode::shrink_to_fit;
    case draft::TextOverflow::visible:
      return text::TextOverflowMode::visible;
  }
  return text::TextOverflowMode::visible;
}

text::TextDirectionMode map_direction(draft::TextDirection d) noexcept {
  switch (d) {
    case draft::TextDirection::ltr:
      return text::TextDirectionMode::ltr;
    case draft::TextDirection::rtl:
      return text::TextDirectionMode::rtl;
    case draft::TextDirection::auto_dir:
      return text::TextDirectionMode::auto_detect;
  }
  return text::TextDirectionMode::auto_detect;
}

text::TextBackgroundMode map_bg_mode(draft::TextBackgroundMode m) noexcept {
  return m == draft::TextBackgroundMode::per_line ? text::TextBackgroundMode::per_line
                                                  : text::TextBackgroundMode::block;
}

}  // namespace

text::RgbaColor parse_draft_hex_color(std::string_view hex, text::RgbaColor fallback) noexcept {
  if (hex.empty() || hex[0] != '#' || (hex.size() != 7U && hex.size() != 9U)) {
    return fallback;
  }
  auto nib = [](char ch) noexcept -> int {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
  };
  auto byte_at = [&](std::size_t pos) noexcept -> int {
    const int hi = nib(hex[pos]);
    const int lo = nib(hex[pos + 1U]);
    return (hi < 0 || lo < 0) ? -1 : ((hi << 4) | lo);
  };
  const int r = byte_at(1U);
  const int g = byte_at(3U);
  const int b = byte_at(5U);
  const int a = (hex.size() == 9U) ? byte_at(7U) : 255;
  if (r < 0 || g < 0 || b < 0 || a < 0) {
    return fallback;
  }
  return text::RgbaColor{static_cast<std::uint8_t>(r), static_cast<std::uint8_t>(g),
                         static_cast<std::uint8_t>(b), static_cast<std::uint8_t>(a)};
}

text::TextLayoutStyle to_text_layout_style(const draft::TextStyleParams& style, double local_ms,
                                           float max_width_px, float max_height_px,
                                           std::string_view language) {
  text::TextLayoutStyle out;
  out.font_asset_id = style.font_asset_id;
  out.font_family = style.font_family;
  const double fs = style.font_size.eval(local_ms);
  out.font_size = static_cast<float>(std::clamp(std::isfinite(fs) ? fs : 48.0, 1.0, 1024.0));
  out.font_weight = style.font_weight;
  out.italic = style.italic;
  out.underline = style.underline;
  out.strikethrough = style.strikethrough;
  out.line_height = static_cast<float>(std::clamp(style.line_height, 0.5, 4.0));
  out.letter_spacing = static_cast<float>(style.letter_spacing);
  out.align = map_align(style.align);
  out.wrap_mode = map_wrap(style.wrap_mode);
  out.max_lines = style.max_lines;
  out.overflow = map_overflow(style.overflow);
  out.min_font_size = static_cast<float>(std::clamp(style.min_font_size, 1.0, 256.0));
  out.direction = map_direction(style.direction);
  out.color = parse_draft_hex_color(style.color, {255, 255, 255, 255});
  out.stroke_color = parse_draft_hex_color(style.stroke_color, {0, 0, 0, 255});
  out.stroke_width = static_cast<float>(std::max(0.0, style.stroke_width));
  out.shadow_color = parse_draft_hex_color(style.shadow_color, {0, 0, 0, 128});
  out.shadow_offset_x = static_cast<float>(style.shadow_offset_x);
  out.shadow_offset_y = static_cast<float>(style.shadow_offset_y);
  out.shadow_blur = static_cast<float>(std::max(0.0, style.shadow_blur));
  out.background_color = style.background_color.empty()
                             ? text::RgbaColor{0, 0, 0, 0}
                             : parse_draft_hex_color(style.background_color, {0, 0, 0, 0});
  out.background_radius = static_cast<float>(std::max(0.0, style.background_radius));
  out.background_padding_x = static_cast<float>(std::max(0.0, style.background_padding_x));
  out.background_padding_y = static_cast<float>(std::max(0.0, style.background_padding_y));
  out.background_mode = map_bg_mode(style.background_mode);
  out.max_width_px = std::max(0.0F, max_width_px);
  out.max_height_px = std::max(0.0F, max_height_px);
  out.language = language.empty() ? std::string("en") : std::string(language);
  return out;
}

std::vector<text::TextSpanOverride> to_text_span_overrides(
    const std::vector<draft::TextSpan>& spans,
    const std::vector<core::SpanEffectOutlet>* outlets) {
  std::vector<text::TextSpanOverride> out;
  out.reserve(spans.size() + (outlets != nullptr ? outlets->size() : 0U));
  for (const draft::TextSpan& s : spans) {
    if (s.end <= s.start) {
      continue;
    }
    text::TextSpanOverride ov;
    ov.start = s.start;
    ov.end = s.end;
    ov.font_asset_id = s.font_asset_id;
    ov.font_family = s.font_family;
    ov.font_weight = s.font_weight;
    ov.italic = s.italic;
    ov.underline = s.underline;
    ov.strikethrough = s.strikethrough;
    if (s.font_size.has_value()) ov.font_size = static_cast<float>(*s.font_size);
    if (s.font_size_scale.has_value()) ov.font_size_scale = static_cast<float>(*s.font_size_scale);
    if (s.color.has_value()) ov.color = parse_draft_hex_color(*s.color, {255, 255, 255, 255});
    if (s.stroke_color.has_value()) {
      ov.stroke_color = parse_draft_hex_color(*s.stroke_color, {0, 0, 0, 255});
    }
    if (s.stroke_width.has_value()) {
      ov.stroke_width = static_cast<float>(std::max(0.0, *s.stroke_width));
    }
    if (s.background_color.has_value()) {
      ov.background_color = parse_draft_hex_color(*s.background_color, {0, 0, 0, 0});
    }
    if (s.baseline_offset.has_value()) ov.baseline_offset = static_cast<float>(*s.baseline_offset);
    out.push_back(std::move(ov));
  }
  if (outlets != nullptr) {
    for (const core::SpanEffectOutlet& outlet : *outlets) {
      for (const auto& [cp_start, cp_end] : outlet.codepoint_ranges) {
        if (cp_end <= cp_start) {
          continue;
        }
        text::TextSpanOverride port_ov;
        port_ov.start = cp_start;
        port_ov.end = cp_end;
        port_ov.effect_port = outlet.port;
        out.push_back(std::move(port_ov));
      }
    }
  }
  return out;
}

std::vector<text::TextAnimatorSpec> to_text_animator_specs(
    const std::vector<draft::TextAnimator>& animators, std::uint64_t clip_seed) {
  std::vector<text::TextAnimatorSpec> out;
  out.reserve(animators.size());
  for (const draft::TextAnimator& a : animators) {
    text::TextAnimatorSpec spec;
    if (a.preset == "typewriter") {
      spec = text::make_preset_animator(text::TextAnimatorPreset::typewriter,
                                        static_cast<double>(a.duration_ms));
    } else if (a.preset == "fade_up") {
      spec = text::make_preset_animator(text::TextAnimatorPreset::fade_up,
                                        static_cast<double>(a.duration_ms));
    } else if (a.preset == "pop_in") {
      spec = text::make_preset_animator(text::TextAnimatorPreset::pop_in,
                                        static_cast<double>(a.duration_ms));
    } else if (a.preset == "wave_loop") {
      spec = text::make_preset_animator(text::TextAnimatorPreset::wave_loop,
                                        static_cast<double>(a.period_ms));
    } else {
      spec.phase = static_cast<text::TextAnimatorPhase>(a.phase);
      spec.unit = static_cast<text::TextAnimatorUnit>(a.unit);
      spec.order = static_cast<text::TextAnimatorOrder>(a.order);
      spec.order_space = static_cast<text::TextOrderSpace>(a.order_space);
      spec.scope = static_cast<text::TextAnimatorScope>(a.scope);
      spec.duration_ms = static_cast<double>(a.duration_ms);
      spec.delay_ms = static_cast<double>(a.delay_ms);
      spec.start_ms = static_cast<double>(a.start_ms);
      spec.end_ms = static_cast<double>(a.end_ms);
      spec.period_ms = static_cast<double>(a.period_ms);
      spec.overlap = a.overlap;
      spec.easing = a.easing;
      spec.ease = {static_cast<float>(a.ease[0]), static_cast<float>(a.ease[1]),
                   static_cast<float>(a.ease[2]), static_cast<float>(a.ease[3])};
      spec.seed = a.seed != 0ULL ? a.seed : clip_seed;
      spec.offset_x = static_cast<float>(a.offset_x);
      spec.offset_y = static_cast<float>(a.offset_y);
      spec.scale_x = static_cast<float>(a.scale_x);
      spec.scale_y = static_cast<float>(a.scale_y);
      spec.rotation_deg = static_cast<float>(a.rotation_deg);
      spec.opacity = static_cast<float>(a.opacity);
      spec.tracking_offset = static_cast<float>(a.tracking_offset);
      if (!a.color.empty()) {
        spec.color = parse_draft_hex_color(a.color, {255, 255, 255, 255});
      }
    }
    out.push_back(std::move(spec));
  }
  return out;
}

std::vector<text::TimedWordRange> to_timed_word_ranges(
    const std::vector<draft::DraftSubtitleWord>& words, std::u32string_view codepoints) {
  std::vector<text::TimedWordRange> out;
  out.reserve(words.size());
  std::uint32_t cursor = 0;
  for (const draft::DraftSubtitleWord& w : words) {
    if (w.end_ms <= w.start_ms) {
      continue;
    }
    text::TimedWordRange r;
    r.start_ms = static_cast<double>(w.start_ms);
    r.end_ms = static_cast<double>(w.end_ms);
    if (w.start.has_value() && w.end.has_value() && *w.end > *w.start) {
      r.cp_start = *w.start;
      r.cp_end = *w.end;
    } else if (!w.text.empty()) {
      auto decoded = text::normalize_and_decode_utf32(w.text, text::UtfDecodeMode::replace_invalid);
      const std::u32string& word_u32 = decoded ? decoded.value().codepoints : std::u32string{};
      if (!word_u32.empty()) {
        const std::size_t pos = codepoints.find(word_u32, cursor);
        if (pos != std::u32string_view::npos) {
          r.cp_start = static_cast<std::uint32_t>(pos);
          r.cp_end = static_cast<std::uint32_t>(pos + word_u32.size());
          cursor = r.cp_end;
        }
      }
    }
    if (r.cp_end > r.cp_start) {
      out.push_back(r);
    }
  }
  return out;
}

std::uint64_t hash_text_layout_key(std::uint64_t snapshot_gen, std::string_view text,
                                   const text::TextLayoutStyle& style,
                                   const std::vector<text::TextSpanOverride>& spans) noexcept {
  std::uint64_t h = kFnvOffset;
  fnv_mix(h, snapshot_gen);
  fnv_mix_str(h, text);
  fnv_mix_str(h, style.font_asset_id);
  fnv_mix_str(h, style.font_family);
  fnv_mix_float(h, style.font_size);
  fnv_mix(h, style.font_weight);
  fnv_mix(h, (style.italic ? 1U : 0U) | (style.underline ? 2U : 0U) |
                 (style.strikethrough ? 4U : 0U));
  fnv_mix_float(h, style.line_height);
  fnv_mix_float(h, style.letter_spacing);
  fnv_mix(h, static_cast<std::uint64_t>(style.align));
  fnv_mix(h, static_cast<std::uint64_t>(style.wrap_mode));
  fnv_mix(h, style.max_lines);
  fnv_mix(h, static_cast<std::uint64_t>(style.overflow));
  fnv_mix_float(h, style.min_font_size);
  fnv_mix(h, static_cast<std::uint64_t>(style.direction));
  fnv_mix_color(h, style.color);
  fnv_mix_color(h, style.stroke_color);
  fnv_mix_float(h, style.stroke_width);
  fnv_mix_color(h, style.shadow_color);
  fnv_mix_float(h, style.shadow_offset_x);
  fnv_mix_float(h, style.shadow_offset_y);
  fnv_mix_float(h, style.shadow_blur);
  fnv_mix_color(h, style.background_color);
  fnv_mix_float(h, style.background_radius);
  fnv_mix_float(h, style.background_padding_x);
  fnv_mix_float(h, style.background_padding_y);
  fnv_mix(h, static_cast<std::uint64_t>(style.background_mode));
  fnv_mix_float(h, style.max_width_px);
  fnv_mix_float(h, style.max_height_px);
  fnv_mix_str(h, style.language);
  fnv_mix(h, spans.size());
  for (const text::TextSpanOverride& s : spans) {
    fnv_mix(h, s.start);
    fnv_mix(h, s.end);
    if (s.font_asset_id) fnv_mix_str(h, *s.font_asset_id);
    if (s.font_family) fnv_mix_str(h, *s.font_family);
    if (s.font_weight) fnv_mix(h, *s.font_weight);
    if (s.font_size) fnv_mix_float(h, *s.font_size);
    if (s.font_size_scale) fnv_mix_float(h, *s.font_size_scale);
    if (s.color) fnv_mix_color(h, *s.color);
    if (s.stroke_color) fnv_mix_color(h, *s.stroke_color);
    if (s.stroke_width) fnv_mix_float(h, *s.stroke_width);
    if (s.background_color) fnv_mix_color(h, *s.background_color);
    if (s.baseline_offset) fnv_mix_float(h, *s.baseline_offset);
    if (s.effect_port) fnv_mix(h, *s.effect_port + 1U);
  }
  return h == 0ULL ? 1ULL : h;
}

std::uint64_t hash_text_raster_key(std::uint64_t layout_key, float raster_scale,
                                   text::TextPixelFormat fmt, std::uint8_t port_tag,
                                   const text::AnimBoundsPadding& pad,
                                   std::int32_t max_tex_dim) noexcept {
  std::uint64_t h = layout_key;
  fnv_mix_float(h, raster_scale);
  fnv_mix(h, static_cast<std::uint64_t>(fmt));
  fnv_mix(h, port_tag);
  fnv_mix_float(h, pad.top);
  fnv_mix_float(h, pad.right);
  fnv_mix_float(h, pad.bottom);
  fnv_mix_float(h, pad.left);
  fnv_mix(h, static_cast<std::uint64_t>(max_tex_dim));
  return h == 0ULL ? 1ULL : h;
}

}  // namespace yacut::editor
