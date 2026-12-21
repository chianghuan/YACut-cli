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

std::string read_speaker_field(const json& obj, const char* key) {
  const json* v = find_key(obj, key);
  if (v == nullptr) {
    return {};
  }
  if (v->is_string()) {
    return v->get<std::string>();
  }
  if (v->is_number_integer()) {
    return std::to_string(v->get<std::int64_t>());
  }
  return {};
}

std::string read_speaker(const json& obj) {
  if (auto s = read_speaker_field(obj, "speaker_id"); !s.empty()) {
    return s;
  }
  if (auto s = read_speaker_field(obj, "speaker"); !s.empty()) {
    return s;
  }
  return {};
}

bool words_have_speaker_change(const std::vector<SubtitleWord>& words) noexcept {
  std::string_view first_speaker;
  for (const auto& w : words) {
    if (w.speaker_id.empty()) {
      continue;
    }
    if (first_speaker.empty()) {
      first_speaker = w.speaker_id;
    } else if (w.speaker_id != first_speaker) {
      return true;
    }
  }
  return false;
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
  SubtitleParseResult result{};
  result.document.source_format = SubtitleFormat::asr_json;
  auto decoded = detail::decode_subtitle_utf8(content, options.fault_tolerant, result.warnings);
  if (!decoded) {
    return decoded.error();
  }
  const std::string& clean = decoded.value();
  const json root = json::parse(clean.begin(), clean.end(), /*cb=*/nullptr,
                                /*allow_exceptions=*/false);
  if (root.is_discarded()) {
    return ErrorCode::decode_failed;
  }

  WordWrapOptions wrap_opts{};
  wrap_opts.max_chars_per_cue = options.max_chars_per_cue;
  wrap_opts.max_cue_duration = options.max_cue_duration;
  wrap_opts.max_word_gap = options.max_word_gap;

  auto append_wrapped = [&](const std::vector<SubtitleWord>& words) {
    auto cues = wrap_words_to_cues(words, wrap_opts);
    for (std::size_t idx = 0; idx < cues.size(); ++idx) {
      if (cues[idx].end == cues[idx].start) {
        result.warnings.push_back("asr_json: zero_duration_cue at " + std::to_string(idx));
        continue;
      }
      result.document.cues.push_back(std::move(cues[idx]));
    }
  };

  if (root.is_array()) {
    const auto words = parse_word_array(root, {}, result.warnings);
    append_wrapped(words);
    detail::stable_sort_cues(result.document.cues);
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
      auto range_ok = detail::validate_cue_time_range(*start, *end, "asr_json", i,
                                                      options.fault_tolerant, result.warnings);
      if (!range_ok) {
        return range_ok.error();
      }
      if (!range_ok.value()) {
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
      cue.end = *end;
      cue.speaker_id = read_speaker(seg);
      cue.text = std::string(trim_ascii(read_string(seg, "text")));
      if (const json* seg_words = find_key(seg, "words"); seg_words != nullptr) {
        cue.words = parse_word_array(*seg_words, cue.speaker_id, result.warnings);
        if (cue.text.empty() && !cue.words.empty()) {
          for (const auto& w : cue.words) {
            if (!cue.text.empty() && detail::needs_space_between(cue.text, w.text)) {
              cue.text.push_back(' ');
            }
            cue.text.append(w.text);
          }
        }
      }
      const bool too_many_chars =
          (options.max_chars_per_cue > 0U) &&
          (detail::utf8_codepoint_count(cue.text) > options.max_chars_per_cue);
      const bool too_long_dur =
          (options.max_cue_duration.count() > 0) && ((cue.end - cue.start) > options.max_cue_duration);
      const bool speaker_split = words_have_speaker_change(cue.words);
      if (!cue.words.empty() && (too_many_chars || too_long_dur || speaker_split)) {
        append_wrapped(cue.words);
      } else {
        result.document.cues.push_back(std::move(cue));
      }
    }
    detail::stable_sort_cues(result.document.cues);
    return result;
  }

  if (const json* words_field = find_key(root, "words");
      words_field != nullptr && words_field->is_array()) {
    const auto words = parse_word_array(*words_field, {}, result.warnings);
    append_wrapped(words);
    detail::stable_sort_cues(result.document.cues);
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
  out.append(root.dump(2, ' ', false, json::error_handler_t::replace));
  out.push_back('\n');
  return out;
}

}  // namespace yacut::text
