// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 字幕编解码公共 API：SRT / WebVTT / ASS / ASR JSON 解析、序列化、格式探测与词级断句。

#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/export.hpp"
#include "yacut/text/subtitle_types.hpp"

namespace yacut::text {

// 根据内容特征与可选文件名后缀探测字幕格式。
YACUT_API SubtitleFormat detect_subtitle_format(std::string_view content,
                                                std::string_view filename_hint = {}) noexcept;

// 返回格式短名："srt" / "vtt" / "ass" / "asr_json" / "unknown"。
YACUT_API std::string_view subtitle_format_name(SubtitleFormat format) noexcept;

// 统一解析入口；format == unknown 时自动探测。
YACUT_API core::Expected<SubtitleParseResult> parse_subtitle(
    std::string_view content, SubtitleFormat format = SubtitleFormat::unknown,
    const SubtitleParseOptions& options = {}, std::string_view filename_hint = {});

YACUT_API core::Expected<SubtitleParseResult> parse_srt(
    std::string_view content, const SubtitleParseOptions& options = {});

YACUT_API core::Expected<SubtitleParseResult> parse_vtt(
    std::string_view content, const SubtitleParseOptions& options = {});

YACUT_API core::Expected<SubtitleParseResult> parse_ass(
    std::string_view content, const SubtitleParseOptions& options = {});

YACUT_API core::Expected<SubtitleParseResult> parse_asr_json(
    std::string_view content, const SubtitleParseOptions& options = {});

// 统一序列化入口。
YACUT_API core::Expected<std::string> serialize_subtitle(
    const SubtitleDocument& doc, SubtitleFormat format,
    const SubtitleSerializeOptions& options = {});

YACUT_API core::Expected<std::string> serialize_srt(
    const SubtitleDocument& doc, const SubtitleSerializeOptions& options = {});

YACUT_API core::Expected<std::string> serialize_vtt(
    const SubtitleDocument& doc, const SubtitleSerializeOptions& options = {});

YACUT_API core::Expected<std::string> serialize_ass(
    const SubtitleDocument& doc, const SubtitleSerializeOptions& options = {});

YACUT_API core::Expected<std::string> serialize_asr_json(
    const SubtitleDocument& doc, const SubtitleSerializeOptions& options = {});

// 将词级时间戳序列按字数、时长、停顿间隔、说话人切换与句末标点自动断句为 SubtitleCue 列表。
YACUT_API std::vector<SubtitleCue> wrap_words_to_cues(
    const std::vector<SubtitleWord>& words, const WordWrapOptions& options = {});

}  // namespace yacut::text
