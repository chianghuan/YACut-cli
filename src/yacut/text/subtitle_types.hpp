// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 字幕数据模型与编解码选项类型（零第三方头文件依赖）。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "yacut/core/timeline/timeline.hpp"
#include "yacut/export.hpp"

namespace yacut::text {

enum class SubtitleFormat : std::uint8_t {
  unknown = 0,
  srt,
  vtt,
  ass,
  asr_json,
};

struct RgbaColor {
  std::uint8_t r = 255;
  std::uint8_t g = 255;
  std::uint8_t b = 255;
  std::uint8_t a = 255;

  bool operator==(const RgbaColor&) const noexcept = default;
};

struct SubtitleWord {
  std::string text;
  core::Timestamp start{0};
  core::Timestamp end{0};
  float confidence = 1.0F;
  std::string speaker_id;

  bool operator==(const SubtitleWord&) const noexcept = default;
};

struct SubtitleSpanStyle {
  bool bold = false;
  bool italic = false;
  bool underline = false;
  bool strikeout = false;
  std::optional<RgbaColor> color;
  std::optional<std::string> font_family;
  std::optional<double> font_size;

  bool operator==(const SubtitleSpanStyle&) const noexcept = default;
};

struct SubtitleSpan {
  std::string text;
  SubtitleSpanStyle style;

  bool operator==(const SubtitleSpan&) const noexcept = default;
};

struct SubtitleStyle {
  std::string name = "Default";
  std::string font_family;
  double font_size = 48.0;
  RgbaColor primary_color{255, 255, 255, 255};
  RgbaColor secondary_color{255, 255, 0, 255};
  RgbaColor outline_color{0, 0, 0, 255};
  RgbaColor back_color{0, 0, 0, 128};
  bool bold = false;
  bool italic = false;
  bool underline = false;
  bool strikeout = false;
  double outline_width = 2.0;
  double shadow_depth = 1.0;
  std::uint8_t alignment = 2;  // ASS numpad 1..9 (2 = bottom-center)
  std::int32_t margin_l = 10;
  std::int32_t margin_r = 10;
  std::int32_t margin_v = 10;
};

struct SubtitlePosition {
  double x = 0.0;
  double y = 0.0;
  bool normalized = false;  // true: 0..1 normalized/percent; false: ASS play_res pixels

  bool operator==(const SubtitlePosition&) const noexcept = default;
};

struct SubtitleCue {
  std::string id;
  core::Timestamp start{0};
  core::Timestamp end{0};
  std::string text;
  std::vector<SubtitleSpan> spans;
  std::vector<SubtitleWord> words;
  std::string style_name;
  std::string speaker_id;
  std::optional<std::uint8_t> alignment;  // ASS numpad 1..9
  std::optional<SubtitlePosition> position;
  std::int32_t layer = 0;
  // WebVTT 扩展 Cue 设置（用于无损往返）。
  std::optional<std::int32_t> vtt_line_number;
  std::optional<double> vtt_size;
  std::string vtt_vertical;
  std::string vtt_region;
  std::string vtt_line_align;
  std::string vtt_position_align;
};

struct SubtitleDocument {
  SubtitleFormat source_format = SubtitleFormat::unknown;
  std::string title;
  std::string language;
  std::int32_t play_res_x = 1920;
  std::int32_t play_res_y = 1080;
  bool scaled_border_and_shadow = true;
  std::int32_t wrap_style = 0;
  std::vector<SubtitleStyle> styles;
  std::vector<SubtitleCue> cues;
};

struct SubtitleParseOptions {
  bool fault_tolerant = true;
  bool strip_html_tags = false;
  std::size_t max_chars_per_cue = 42;
  core::Timestamp max_cue_duration{std::chrono::seconds{5}};
  core::Timestamp max_word_gap{std::chrono::milliseconds{700}};
};

struct SubtitleParseResult {
  SubtitleDocument document;
  std::vector<std::string> warnings;
};

struct SubtitleSerializeOptions {
  bool emit_word_timestamps = false;
  bool emit_inline_tags = true;
  bool emit_bom = false;
};

struct WordWrapOptions {
  std::size_t max_chars_per_cue = 42;
  core::Timestamp max_cue_duration{std::chrono::seconds{5}};
  core::Timestamp max_word_gap{std::chrono::milliseconds{700}};
  bool break_on_speaker_change = true;
  bool break_on_sentence_end = true;
};

}  // namespace yacut::text
