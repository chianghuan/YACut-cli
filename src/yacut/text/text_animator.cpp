// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/text/text_animator.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <unordered_map>

namespace yacut::text {
namespace {

constexpr double kPi = 3.14159265358979323846;

core::ColorRGBA to_color_rgba(const RgbaColor& c) noexcept {
  return core::ColorRGBA{c.r / 255.0F, c.g / 255.0F, c.b / 255.0F, c.a / 255.0F};
}

RgbaColor from_color_rgba(const core::ColorRGBA& c) noexcept {
  auto clamp_u8 = [](float v) -> std::uint8_t {
    return static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0F, 1.0F) * 255.0F));
  };
  return RgbaColor{clamp_u8(c.r), clamp_u8(c.g), clamp_u8(c.b), clamp_u8(c.a)};
}

struct LogicalUnitGroup {
  std::uint32_t line_index = 0;
  float visual_x = 0.0F;
  std::vector<std::uint32_t> grapheme_indices;
};

std::vector<LogicalUnitGroup> build_unit_groups(const CachedTextLayout& layout,
                                                TextAnimatorUnit unit_kind,
                                                const std::vector<TimedWordRange>& timed_words) {
  std::vector<LogicalUnitGroup> groups;
  const std::size_t gcount = layout.graphemes.size();
  if (gcount == 0) return groups;

  if (unit_kind == TextAnimatorUnit::grapheme) {
    for (std::uint32_t i = 0; i < gcount; ++i) {
      const auto& gu = layout.graphemes[i];
      if (!gu.is_whitespace && gu.glyph_end > gu.glyph_begin) {
        groups.push_back(LogicalUnitGroup{gu.line_index, gu.x, {i}});
      }
    }
    return groups;
  }

  if (unit_kind == TextAnimatorUnit::word && !timed_words.empty()) {
    for (const auto& w : timed_words) {
      if (w.cp_end <= w.cp_start) continue;
      LogicalUnitGroup grp;
      grp.visual_x = 1e9F;
      for (std::uint32_t i = 0; i < gcount; ++i) {
        const auto& gu = layout.graphemes[i];
        if (gu.is_whitespace || gu.glyph_end <= gu.glyph_begin) continue;
        if (gu.cp_start >= w.cp_start && gu.cp_start < w.cp_end) {
          if (grp.grapheme_indices.empty()) grp.line_index = gu.line_index;
          grp.visual_x = std::min(grp.visual_x, gu.x);
          grp.grapheme_indices.push_back(i);
        }
      }
      if (!grp.grapheme_indices.empty()) groups.push_back(std::move(grp));
    }
    if (!groups.empty()) return groups;
  }

  std::unordered_map<std::uint32_t, std::size_t> key_to_idx;
  for (std::uint32_t i = 0; i < gcount; ++i) {
    const auto& gu = layout.graphemes[i];
    if (gu.is_whitespace || gu.glyph_end <= gu.glyph_begin) continue;
    const std::uint32_t key =
        (unit_kind == TextAnimatorUnit::line) ? gu.line_index : gu.word_index;
    auto [it, inserted] = key_to_idx.emplace(key, groups.size());
    if (inserted) groups.push_back(LogicalUnitGroup{gu.line_index, gu.x, {}});
    auto& grp = groups[it->second];
    grp.visual_x = std::min(grp.visual_x, gu.x);
    grp.grapheme_indices.push_back(i);
  }
  return groups;
}

std::vector<std::uint32_t> assign_ranks(const std::vector<std::size_t>& subset,
                                        const std::vector<LogicalUnitGroup>& groups,
                                        const TextAnimatorSpec& spec) {
  const auto n = static_cast<std::uint32_t>(subset.size());
  std::vector<std::uint32_t> order(n);
  std::iota(order.begin(), order.end(), 0U);

  if (spec.order_space == TextOrderSpace::visual) {
    std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
      const auto& ga = groups[subset[a]];
      const auto& gb = groups[subset[b]];
      return ga.line_index != gb.line_index ? ga.line_index < gb.line_index
                                            : ga.visual_x < gb.visual_x;
    });
  }

  std::vector<std::uint32_t> ranks(n, 0U);
  if (spec.order == TextAnimatorOrder::forward) {
    for (std::uint32_t pos = 0; pos < n; ++pos) ranks[order[pos]] = pos;
  } else if (spec.order == TextAnimatorOrder::reverse) {
    for (std::uint32_t pos = 0; pos < n; ++pos) ranks[order[pos]] = (n - 1U) - pos;
  } else if (spec.order == TextAnimatorOrder::center_out) {
    const double mid = 0.5 * static_cast<double>(n - 1U);
    std::vector<std::uint32_t> by_dist = order;
    std::stable_sort(by_dist.begin(), by_dist.end(), [&](std::uint32_t a, std::uint32_t b) {
      const auto pa = static_cast<double>(std::find(order.begin(), order.end(), a) - order.begin());
      const auto pb = static_cast<double>(std::find(order.begin(), order.end(), b) - order.begin());
      return std::fabs(pa - mid) < std::fabs(pb - mid);
    });
    for (std::uint32_t r = 0; r < n; ++r) ranks[by_dist[r]] = r;
  } else {
    const auto perm = deterministic_shuffle_indices(n, spec.seed);
    for (std::uint32_t i = 0; i < n; ++i) ranks[order[i]] = perm[i];
  }
  return ranks;
}

void evaluate_karaoke_sweep(const CachedTextLayout& layout,
                            const std::vector<TimedWordRange>& timed_words, double local_ts_ms,
                            EvaluatedTextAnimation& out) {
  for (const auto& w : timed_words) {
    if (w.end_ms <= w.start_ms || local_ts_ms < w.start_ms || local_ts_ms > w.end_ms) continue;
    const float progress = static_cast<float>(
        std::clamp((local_ts_ms - w.start_ms) / (w.end_ms - w.start_ms), 0.0, 1.0));
    if (progress <= 0.0F) continue;

    struct VisualWordRun {
      std::uint32_t line_index = 0;
      float x0 = 0.0F;
      float x1 = 0.0F;
      bool is_rtl = false;
    };
    std::vector<VisualWordRun> vruns;
    for (const auto& line : layout.lines) {
      std::optional<VisualWordRun> open_run;
      for (std::uint32_t gi = line.glyph_begin; gi < line.glyph_end; ++gi) {
        const auto& g = layout.glyphs[gi];
        if (g.cluster >= w.cp_start && g.cluster < w.cp_end) {
          const float gx0 = g.x;
          const float gx1 = g.x + g.advance_x;
          if (open_run && open_run->is_rtl == g.is_rtl && std::fabs(open_run->x1 - gx0) < 1.0F) {
            open_run->x1 = gx1;
          } else {
            if (open_run) vruns.push_back(*open_run);
            open_run = VisualWordRun{line.line_index, gx0, gx1, g.is_rtl};
          }
        } else if (open_run) {
          vruns.push_back(*open_run);
          open_run.reset();
        }
      }
      if (open_run) vruns.push_back(*open_run);
    }

    float w_total = 0.0F;
    for (const auto& r : vruns) w_total += std::max(0.0F, r.x1 - r.x0);
    if (w_total <= 1e-4F) continue;

    float w_accum = 0.0F;
    for (const auto& r : vruns) {
      const float adv = std::max(0.0F, r.x1 - r.x0);
      const float f = std::clamp((progress * w_total - w_accum) / std::max(1e-4F, adv), 0.0F, 1.0F);
      w_accum += adv;
      if (f <= 0.0F) continue;
      const auto& line = layout.lines[r.line_index];
      const float cx0 = r.is_rtl ? (r.x1 - f * adv) : r.x0;
      const float cx1 = r.is_rtl ? r.x1 : (r.x0 + f * adv);
      out.karaoke_rects.push_back(
          KaraokeSweepRect{r.line_index, cx0, cx1, line.y, line.y + line.height, w.highlight_color});
      out.has_active_transform = true;
    }
  }
}

}  // namespace

EvaluatedTextAnimation evaluate_text_animation(
    const CachedTextLayout& layout, TextAlignMode align,
    const std::vector<TextAnimatorSpec>& animators,
    const std::vector<TimedWordRange>& timed_words, double local_ts_ms, double clip_duration_ms) {
  EvaluatedTextAnimation out;
  const std::size_t gcount = layout.graphemes.size();
  out.units.resize(gcount);
  std::vector<float> tracking_per_grapheme(gcount, 0.0F);

  const double clip_dur = std::max(0.0, clip_duration_ms);
  double max_in_dur = 0.0;
  double max_out_dur = 0.0;
  for (const auto& a : animators) {
    if (a.phase == TextAnimatorPhase::in) max_in_dur = std::max(max_in_dur, std::max(0.0, a.duration_ms));
    else if (a.phase == TextAnimatorPhase::out) max_out_dur = std::max(max_out_dur, std::max(0.0, a.duration_ms));
  }
  double in_scale = 1.0;
  double out_scale = 1.0;
  if (clip_dur > 0.0 && max_in_dur + max_out_dur > clip_dur && (max_in_dur + max_out_dur) > 0.0) {
    const double clamped_in = clip_dur * max_in_dur / (max_in_dur + max_out_dur);
    const double clamped_out = clip_dur - clamped_in;
    in_scale = max_in_dur > 0.0 ? clamped_in / max_in_dur : 1.0;
    out_scale = max_out_dur > 0.0 ? clamped_out / max_out_dur : 1.0;
  }

  for (const auto& spec : animators) {
    auto groups = build_unit_groups(layout, spec.unit, timed_words);
    if (groups.empty()) continue;

    double phase_t = 0.0;
    double phase_dur = 0.0;
    if (spec.phase == TextAnimatorPhase::in) {
      phase_dur = std::max(0.0, spec.duration_ms) * in_scale;
      phase_t = local_ts_ms - spec.delay_ms;
    } else if (spec.phase == TextAnimatorPhase::out) {
      phase_dur = std::max(0.0, spec.duration_ms) * out_scale;
      phase_t = local_ts_ms - std::max(0.0, clip_dur - phase_dur - spec.delay_ms);
    } else if (spec.phase == TextAnimatorPhase::range) {
      const double s_ms = std::clamp(spec.start_ms, 0.0, clip_dur);
      const double e_ms = std::clamp(spec.end_ms, 0.0, clip_dur);
      if (e_ms <= s_ms) continue;
      phase_dur = e_ms - s_ms;
      phase_t = local_ts_ms - s_ms;
    } else {
      if (spec.period_ms <= 0.0) continue;
      phase_dur = spec.period_ms;
      phase_t = std::max(0.0, local_ts_ms - spec.delay_ms);
    }
    if (phase_dur <= 0.0) continue;

    std::vector<std::vector<std::size_t>> buckets;
    if (spec.scope == TextAnimatorScope::text) {
      buckets.emplace_back(groups.size());
      std::iota(buckets.back().begin(), buckets.back().end(), 0U);
    } else {
      std::unordered_map<std::uint32_t, std::size_t> lb;
      for (std::size_t i = 0; i < groups.size(); ++i) {
        auto [it, ins] = lb.emplace(groups[i].line_index, buckets.size());
        if (ins) buckets.emplace_back();
        buckets[it->second].push_back(i);
      }
    }

    const double overlap = std::clamp(spec.overlap, 0.0, 1.0);
    for (const auto& subset : buckets) {
      const auto n = static_cast<std::uint32_t>(subset.size());
      if (n == 0) continue;
      const auto ranks = assign_ranks(subset, groups, spec);
      const double unit_dur =
          phase_dur / std::max(1e-9, n <= 1U ? 1.0 : (1.0 + static_cast<double>(n - 1U) * (1.0 - overlap)));

      for (std::uint32_t idx = 0; idx < n; ++idx) {
        double weight = 0.0;
        if (spec.phase == TextAnimatorPhase::loop) {
          const double shift =
              n <= 1U ? 0.0 : (static_cast<double>(ranks[idx]) / static_cast<double>(n)) * (1.0 - overlap);
          weight = 0.5 - 0.5 * std::cos(2.0 * kPi * std::fmod(phase_t / spec.period_ms + shift, 1.0));
        } else {
          const double u_start = n <= 1U ? 0.0 : (static_cast<double>(ranks[idx]) * unit_dur * (1.0 - overlap));
          const double eased =
              core::eval_easing(spec.easing, spec.ease, std::clamp((phase_t - u_start) / unit_dur, 0.0, 1.0));
          weight = (spec.phase == TextAnimatorPhase::in) ? (1.0 - eased) : eased;
        }

        const float w = static_cast<float>(weight);
        for (std::uint32_t gi : groups[subset[idx]].grapheme_indices) {
          auto& st = out.units[gi];
          st.offset_x += spec.offset_x * w;
          st.offset_y += spec.offset_y * w;
          st.rotation_deg += spec.rotation_deg * w;
          st.scale_x *= (1.0F + (spec.scale_x - 1.0F) * w);
          st.scale_y *= (1.0F + (spec.scale_y - 1.0F) * w);
          st.opacity = std::clamp(st.opacity * (1.0F + (spec.opacity - 1.0F) * w), 0.0F, 1.0F);
          tracking_per_grapheme[gi] += spec.tracking_offset * w;
          if (spec.color.has_value() && w > 1e-4F) {
            RgbaColor base_c = st.color_override.value_or(
                layout.graphemes[gi].glyph_begin < layout.glyphs.size()
                    ? layout.glyphs[layout.graphemes[gi].glyph_begin].color
                    : RgbaColor{255, 255, 255, 255});
            st.color_override = from_color_rgba(core::ValueInterpolator<core::ColorRGBA>::lerp(
                to_color_rgba(base_c), to_color_rgba(*spec.color), std::clamp(weight, 0.0, 1.0),
                static_cast<std::uint8_t>(spec.color_interp)));
          }
          out.has_active_transform = true;
        }
      }
    }
  }

  for (const auto& line : layout.lines) {
    std::vector<std::uint32_t> line_gs;
    for (std::uint32_t gi = 0; gi < gcount; ++gi) {
      const auto& gu = layout.graphemes[gi];
      if (gu.line_index == line.line_index && gu.glyph_end > gu.glyph_begin) line_gs.push_back(gi);
    }
    if (line_gs.size() <= 1U) continue;
    std::stable_sort(line_gs.begin(), line_gs.end(), [&](std::uint32_t a, std::uint32_t b) {
      return layout.graphemes[a].x < layout.graphemes[b].x;
    });

    std::vector<float> cum(line_gs.size(), 0.0F);
    float acc = 0.0F;
    for (std::size_t i = 0; i < line_gs.size(); ++i) {
      cum[i] = acc;
      acc += tracking_per_grapheme[line_gs[i]];
    }
    const float delta_l = cum.back();
    if (std::fabs(delta_l) < 1e-6F) continue;
    const TextAlignMode eff_align =
        layout.base_is_rtl
            ? (align == TextAlignMode::left
                   ? TextAlignMode::right
                   : (align == TextAlignMode::right ? TextAlignMode::left : TextAlignMode::center))
            : align;
    const float base_shift = eff_align == TextAlignMode::center
                                 ? -0.5F * delta_l
                                 : (eff_align == TextAlignMode::right ? -delta_l : 0.0F);
    for (std::size_t i = 0; i < line_gs.size(); ++i) {
      out.units[line_gs[i]].offset_x += cum[i] + base_shift;
    }
  }

  evaluate_karaoke_sweep(layout, timed_words, local_ts_ms, out);
  return out;
}

}  // namespace yacut::text
