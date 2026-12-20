// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/text/subtitle_codec.hpp"

#if !defined(__cpp_exceptions) && !defined(__EXCEPTIONS) && !defined(_CPPUNWIND)
#define JSON_NOEXCEPTION 1
#endif

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/text/subtitle_codec_internal.hpp"

namespace yacut::text {
namespace {

using core::ErrorCode;
using detail::kUtf8Bom;
using detail::seconds_to_timestamp;
using detail::strip_utf8_bom;
using detail::timestamp_to_seconds;
using detail::trim_ascii;
using nlohmann::json;

const json* find_key(const json& obj, const char* key) {
  if (!obj.is_object()) {
    return nullptr;
  }
  const auto it = obj.find(key);
  return it == obj.end() ? nullptr : &*it;
}

std::optional<double> read_number(const json& obj, const char* key) {
  const json* v = find_key(obj, key);
  if (v == nullptr || !v->is_number()) {
    return std::nullopt;
  }
  const double d = v->get<double>();
  return std::isfinite(d) ? std::optional<double>{d} : std::nullopt;
}

std::string read_string(const json& obj, const char* key) {
  const json* v = find_key(obj, key);
  if (v == nullptr || !v->is_string()) {
    return {};
  }
  return v->get<std::string>();
}

std::optional<core::Timestamp> read_time(const json& obj, const char* sec_key,
                                         const char* ms_key) {
  if (const auto s = read_number(obj, sec_key)) {
    return seconds_to_timestamp(*s);
  }
  if (const auto ms = read_number(obj, ms_key)) {
    return seconds_to_timestamp(*ms / 1000.0);
  }
  return std::nullopt;
}

std::string read_speaker(const json& obj) {
  if (auto s = read_string(obj, "speaker_id"); !s.empty()) {
    return s;
  }
  if (auto s = read_string(obj, "speaker"); !s.empty()) {
    return s;
  }
  return {};
}

std::optional<SubtitleWord> parse_word_obj(const json& obj, std::string_view default_speaker) {
  if (!obj.is_object()) {
    return std::nullopt;
  }
  std::string word_text = read_string(obj, "word");
  if (word_text.empty()) {
    word_text = read_string(obj, "text");
  }
  const auto start = read_time(obj, "start", "start_ms");
  const auto end = read_time(obj, "end", "end_ms");
  if (word_text.empty() || !start.has_value() || !end.has_value()) {
    return std::nullopt;
  }
  SubtitleWord w{};
  w.text = std::string(trim_ascii(word_text));
  w.start = *start;
  w.end = std::max(*start, *end);
  if (const auto conf = read_number(obj, "confidence")) {
    w.confidence = static_cast<float>(std::clamp(*conf, 0.0, 1.0));
  } else if (const auto prob = read_number(obj, "probability")) {
    w.confidence = static_cast<float>(std::clamp(*prob, 0.0, 1.0));
  }
  w.speaker_id = read_speaker(obj);
  if (w.speaker_id.empty()) {
    w.speaker_id = std::string(default_speaker);
  }
  return w;
}

std::vector<SubtitleWord> parse_word_array(const json& arr, std::string_view default_speaker,
                                           std::vector<std::string>& warnings) {
  std::vector<SubtitleWord> words;
  if (!arr.is_array()) {
    return words;
  }
  words.reserve(arr.size());
  for (std::size_t i = 0; i < arr.size(); ++i) {
    if (auto w = parse_word_obj(arr[i], default_speaker)) {
      if (!w->text.empty()) {
        words.push_back(std::move(*w));
      }
    } else {
      warnings.push_back("asr_json: skipped malformed word at index " + std::to_string(i));
    }
  }
  return words;
}

}  // namespace

core::Expected<SubtitleParseResult> parse_asr_json(std::string_view content,
                                                   const SubtitleParseOptions& options) {
  const std::string_view clean = strip_utf8_bom(content);
  const json root = json::parse(clean.begin(), clean.end(), /*cb=*/nullptr,
                                /*allow_exceptions=*/false);
  if (root.is_discarded()) {
    return ErrorCode::decode_failed;
  }

  SubtitleParseResult result{};
  result.document.source_format = SubtitleFormat::asr_json;

  WordWrapOptions wrap_opts{};
  wrap_opts.max_chars_per_cue = options.max_chars_per_cue;
  wrap_opts.max_cue_duration = options.max_cue_duration;
  wrap_opts.max_word_gap = options.max_word_gap;

  if (root.is_array()) {
    const auto words = parse_word_array(root, {}, result.warnings);
    result.document.cues = wrap_words_to_cues(words, wrap_opts);
    return result;
  }
  if (!root.is_object()) {
    return ErrorCode::decode_failed;
  }

  result.document.language = read_string(root, "language");
  result.document.title = read_string(root, "title");

  if (const json* segments = find_key(root, "segments");
      segments != nullptr && segments->is_array()) {
    for (std::size_t i = 0; i < segments->size(); ++i) {
      const json& seg = (*segments)[i];
      if (!seg.is_object()) {
        if (!options.fault_tolerant) {
          return ErrorCode::decode_failed;
        }
        result.warnings.push_back("asr_json: non-object segment at index " + std::to_string(i));
        continue;
      }
      const auto start = read_time(seg, "start", "start_ms");
      const auto end = read_time(seg, "end", "end_ms");
      if (!start.has_value() || !end.has_value()) {
        if (!options.fault_tolerant) {
          return ErrorCode::decode_failed;
        }
        result.warnings.push_back("asr_json: missing timestamps in segment " + std::to_string(i));
        continue;
      }
      SubtitleCue cue{};
      cue.id = read_string(seg, "id");
      if (cue.id.empty()) {
        if (const json* id_num = find_key(seg, "id"); id_num != nullptr && id_num->is_number()) {
          cue.id = std::to_string(id_num->get<std::int64_t>());
        }
      }
      cue.start = *start;
      cue.end = std::max(*start, *end);
      cue.speaker_id = read_speaker(seg);
      cue.text = std::string(trim_ascii(read_string(seg, "text")));
      if (const json* seg_words = find_key(seg, "words"); seg_words != nullptr) {
        cue.words = parse_word_array(*seg_words, cue.speaker_id, result.warnings);
        if (cue.text.empty() && !cue.words.empty()) {
          for (std::size_t w = 0; w < cue.words.size(); ++w) {
            if (w > 0) {
              cue.text.push_back(' ');
            }
            cue.text.append(cue.words[w].text);
          }
        }
      }
      result.document.cues.push_back(std::move(cue));
    }
    return result;
  }

  if (const json* words_field = find_key(root, "words");
      words_field != nullptr && words_field->is_array()) {
    const auto words = parse_word_array(*words_field, {}, result.warnings);
    result.document.cues = wrap_words_to_cues(words, wrap_opts);
    return result;
  }

  if (!options.fault_tolerant) {
    return ErrorCode::decode_failed;
  }
  result.warnings.push_back("asr_json: neither 'segments' nor 'words' array found");
  return result;
}

core::Expected<std::string> serialize_asr_json(const SubtitleDocument& doc,
                                               const SubtitleSerializeOptions& options) {
  json root = json::object();
  if (!doc.language.empty()) {
    root["language"] = doc.language;
  }
  if (!doc.title.empty()) {
    root["title"] = doc.title;
  }

  json segments = json::array();
  for (std::size_t i = 0; i < doc.cues.size(); ++i) {
    const auto& cue = doc.cues[i];
    json seg = json::object();
    seg["id"] = cue.id.empty() ? std::to_string(i) : cue.id;
    seg["start"] = timestamp_to_seconds(cue.start);
    seg["end"] = timestamp_to_seconds(cue.end);
    seg["text"] = cue.text;
    if (!cue.speaker_id.empty()) {
      seg["speaker_id"] = cue.speaker_id;
    }
    if (!cue.words.empty()) {
      json words_arr = json::array();
      for (const auto& w : cue.words) {
        json wo = json::object();
        wo["word"] = w.text;
        wo["start"] = timestamp_to_seconds(w.start);
        wo["end"] = timestamp_to_seconds(w.end);
        wo["confidence"] = w.confidence;
        if (!w.speaker_id.empty()) {
          wo["speaker_id"] = w.speaker_id;
        }
        words_arr.push_back(std::move(wo));
      }
      seg["words"] = std::move(words_arr);
    }
    segments.push_back(std::move(seg));
  }
  root["segments"] = std::move(segments);

  std::string out;
  if (options.emit_bom) {
    out.append(kUtf8Bom);
  }
  out.append(root.dump(2));
  out.push_back('\n');
  return out;
}

}  // namespace yacut::text
