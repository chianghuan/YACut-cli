// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/export_subtitle.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "yacut/core/platform/atomic_file.hpp"
#include "yacut/text/subtitle_codec.hpp"

namespace yacut::editor::detail {
namespace {

std::string to_lower_ascii(std::string_view text) {
  std::string out(text);
  for (char& ch : out) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return out;
}

std::optional<text::RgbaColor> parse_hex_rgba(std::string_view hex) noexcept {
  if (hex.empty() || hex[0] != '#' || (hex.size() != 7U && hex.size() != 9U)) return std::nullopt;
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
  const int r = byte_at(1U), g = byte_at(3U), b = byte_at(5U), a = (hex.size() == 9U) ? byte_at(7U) : 255;
  if (r < 0 || g < 0 || b < 0 || a < 0) return std::nullopt;
  return text::RgbaColor{static_cast<std::uint8_t>(r), static_cast<std::uint8_t>(g),
                         static_cast<std::uint8_t>(b), static_cast<std::uint8_t>(a)};
}

core::Expected<std::string> read_utf8_file(const std::string& path_utf8) {
  std::ifstream input(core::utf8_to_path(path_utf8), std::ios::binary);
  if (!input.is_open()) return core::ErrorCode::container_open_failed;
  std::string data((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  if (input.bad()) return core::ErrorCode::container_read_failed;
  return data;
}

std::string escape_ass_packet_text(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 8U);
  for (char ch : text) {
    if (ch == '\r') continue;
    if (ch == '\n') out += "\\N";
    else out.push_back(ch);
  }
  return out;
}

std::vector<std::uint8_t> encode_subtitle_packet_payload(hal::SubtitleCodec codec,
                                                         const text::SubtitleCue& cue,
                                                         std::size_t read_order) {
  std::vector<std::uint8_t> bytes;
  if (codec == hal::SubtitleCodec::mov_text) {
    const std::size_t len = std::min<std::size_t>(cue.text.size(), 65535U);
    bytes.reserve(2U + len);
    bytes.push_back(static_cast<std::uint8_t>((len >> 8U) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>(len & 0xFFU));
    bytes.insert(bytes.end(), cue.text.begin(), cue.text.begin() + static_cast<std::ptrdiff_t>(len));
    return bytes;
  }
  if (codec == hal::SubtitleCodec::ass) {
    const std::string style = cue.style_name.empty() ? std::string("Default") : cue.style_name;
    const std::string line = std::to_string(read_order) + "," + std::to_string(cue.layer) + "," +
                             style + "," + cue.speaker_id + ",0,0,0,," +
                             escape_ass_packet_text(cue.text);
    bytes.assign(line.begin(), line.end());
    return bytes;
  }
  bytes.assign(cue.text.begin(), cue.text.end());
  return bytes;
}

std::vector<std::uint8_t> build_ass_extradata(const text::SubtitleDocument& doc) {
  text::SubtitleDocument header_doc = doc;
  header_doc.cues.clear();
  auto serialized = text::serialize_ass(header_doc);
  if (!serialized) return {};
  return std::vector<std::uint8_t>(serialized.value().begin(), serialized.value().end());
}

std::pair<text::SubtitleFormat, std::string_view> sidecar_spec(SubtitleSidecarFormat fmt) noexcept {
  switch (fmt) {
    case SubtitleSidecarFormat::srt: return {text::SubtitleFormat::srt, ".srt"};
    case SubtitleSidecarFormat::vtt: return {text::SubtitleFormat::vtt, ".vtt"};
    case SubtitleSidecarFormat::ass: return {text::SubtitleFormat::ass, ".ass"};
    case SubtitleSidecarFormat::none: return {text::SubtitleFormat::unknown, {}};
  }
  return {text::SubtitleFormat::unknown, {}};
}

std::string sanitize_filename_token(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (char ch : raw) {
    const auto uc = static_cast<unsigned char>(ch);
    out.push_back((std::isalnum(uc) != 0 || ch == '-' || ch == '_') ? ch : '_');
  }
  return out;
}

core::Status write_file_atomic(const std::filesystem::path& target, std::string_view content) {
  std::filesystem::path staged = target;
  staged += ".part";
  {
    std::ofstream out(staged, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return core::ErrorCode::container_write_failed;
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out.good()) {
      out.close();
      std::error_code ec;
      std::filesystem::remove(staged, ec);
      return core::ErrorCode::container_write_failed;
    }
  }
  if (const core::Status st = core::atomic_replace_file(staged, target); !st.ok()) {
    std::error_code ec;
    std::filesystem::remove(staged, ec);
    return st;
  }
  return {};
}

}  // namespace

core::Expected<hal::SubtitleCodec> resolve_soft_subtitle_codec(
    std::string_view container_format, SubtitleSoftCodec requested) noexcept {
  const std::string fmt = to_lower_ascii(container_format);
  if (fmt == "mp4" || fmt == "mov") {
    if (requested == SubtitleSoftCodec::auto_select || requested == SubtitleSoftCodec::mov_text) {
      return hal::SubtitleCodec::mov_text;
    }
    return core::ErrorCode::unsupported_format;
  }
  if (fmt == "mkv" || fmt == "matroska") {
    if (requested == SubtitleSoftCodec::auto_select || requested == SubtitleSoftCodec::subrip) {
      return hal::SubtitleCodec::subrip;
    }
    if (requested == SubtitleSoftCodec::ass) return hal::SubtitleCodec::ass;
    if (requested == SubtitleSoftCodec::webvtt) return hal::SubtitleCodec::webvtt;
    return core::ErrorCode::unsupported_format;
  }
  if (fmt == "webm" &&
      (requested == SubtitleSoftCodec::auto_select || requested == SubtitleSoftCodec::webvtt)) {
    return hal::SubtitleCodec::webvtt;
  }
  return core::ErrorCode::unsupported_format;
}

core::Expected<PreparedSubtitleExport> prepare_subtitle_export(
    const EditorContent& content, const ExportConfig& config, std::chrono::nanoseconds export_in,
    std::chrono::nanoseconds export_out) {
  PreparedSubtitleExport out{};
  if (content.subtitle_tracks.empty()) return out;

  std::unordered_set<std::string> filter(config.subtitle.track_ids.begin(),
                                         config.subtitle.track_ids.end());
  std::vector<const SubtitleTrackEntry*> selected;
  for (const SubtitleTrackEntry& track : content.subtitle_tracks) {
    if (filter.empty() || filter.count(track.id) > 0U) selected.push_back(&track);
  }
  if (selected.empty()) return out;

  out.has_active_tracks = true;
  if (config.subtitle.mode == SubtitleExportMode::burn_in) {
    return core::ErrorCode::unsupported_format;
  }
  if (config.subtitle.mode == SubtitleExportMode::soft_mux) {
    if (!config.video.enabled) return core::ErrorCode::invalid_argument;
    auto codec = resolve_soft_subtitle_codec(config.container.format, config.subtitle.soft_codec);
    if (!codec) return codec.error();
    out.soft_mux_enabled = true;
    out.soft_codec = codec.value();
  }

  out.tracks.reserve(selected.size());
  for (const SubtitleTrackEntry* src : selected) {
    PreparedSubtitleTrack prepared;
    prepared.track_id = src->id;
    prepared.language = src->language;
    prepared.document.title = src->id;
    prepared.document.language = src->language;
    prepared.document.play_res_x =
        content.canvas_width > 0U ? static_cast<std::int32_t>(content.canvas_width) : 1920;
    prepared.document.play_res_y =
        content.canvas_height > 0U ? static_cast<std::int32_t>(content.canvas_height) : 1080;

    if (!src->asset_path.empty()) {
      auto raw = read_utf8_file(src->asset_path);
      if (!raw) return raw.error();
      auto parsed =
          text::parse_subtitle(raw.value(), text::SubtitleFormat::unknown, {}, src->asset_path);
      if (!parsed) return parsed.error();
      text::SubtitleDocument& pdoc = parsed.value().document;
      if (prepared.language.empty() && !pdoc.language.empty()) {
        prepared.language = pdoc.language;
        prepared.document.language = pdoc.language;
      }
      prepared.document.styles = std::move(pdoc.styles);
      prepared.document.cues.insert(prepared.document.cues.end(),
                                    std::make_move_iterator(pdoc.cues.begin()),
                                    std::make_move_iterator(pdoc.cues.end()));
    }

    for (const SubtitleClipEntry& clip : src->clips) {
      text::SubtitleCue cue;
      cue.id = clip.id;
      cue.start = std::chrono::milliseconds(clip.timeline_start_ms);
      cue.end = std::chrono::milliseconds(clip.timeline_end_ms);
      cue.text = clip.text;
      if (clip.bold || clip.italic || clip.underline ||
          (clip.color != "#FFFFFFFF" && !clip.color.empty())) {
        text::SubtitleSpan span{clip.text,
                                {clip.bold, clip.italic, clip.underline, false,
                                 clip.color != "#FFFFFFFF" ? parse_hex_rgba(clip.color)
                                                           : std::nullopt}};
        cue.spans.push_back(std::move(span));
      }
      prepared.document.cues.push_back(std::move(cue));
    }

    std::vector<text::SubtitleCue> trimmed;
    trimmed.reserve(prepared.document.cues.size());
    for (text::SubtitleCue& cue : prepared.document.cues) {
      if (cue.end <= export_in || cue.start >= export_out) continue;
      cue.start = std::max(cue.start, export_in) - export_in;
      cue.end = std::min(cue.end, export_out) - export_in;
      if (cue.end > cue.start) trimmed.push_back(std::move(cue));
    }
    std::sort(trimmed.begin(), trimmed.end(),
              [](const text::SubtitleCue& a, const text::SubtitleCue& b) {
                if (a.start != b.start) return a.start < b.start;
                if (a.end != b.end) return a.end < b.end;
                return a.id < b.id;
              });
    prepared.document.cues = std::move(trimmed);

    if (out.soft_mux_enabled) {
      hal::SubtitleStreamParams sp;
      sp.codec = out.soft_codec;
      sp.language = prepared.language;
      sp.title = prepared.track_id;
      sp.is_default = out.soft_streams.empty();
      if (out.soft_codec == hal::SubtitleCodec::ass) {
        sp.extradata = build_ass_extradata(prepared.document);
      }
      out.soft_streams.push_back(std::move(sp));
    }
    out.tracks.push_back(std::move(prepared));
  }
  return out;
}

core::Status emit_soft_subtitle_packets(const PreparedSubtitleExport& prepared,
                                        std::span<const std::uint8_t> stream_indices,
                                        ffmpeg::Muxer& muxer) {
  if (!prepared.soft_mux_enabled) return {};
  if (stream_indices.size() != prepared.tracks.size()) return core::ErrorCode::invalid_argument;
  for (std::size_t ti = 0; ti < prepared.tracks.size(); ++ti) {
    const PreparedSubtitleTrack& track = prepared.tracks[ti];
    for (std::size_t ci = 0; ci < track.document.cues.size(); ++ci) {
      const text::SubtitleCue& cue = track.document.cues[ci];
      const std::vector<std::uint8_t> payload =
          encode_subtitle_packet_payload(prepared.soft_codec, cue, ci);
      const std::int64_t start_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(cue.start).count();
      const std::int64_t end_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(cue.end).count();
      hal::EncodedPacket pkt{};
      pkt.data = payload;
      pkt.pts = cue.start;
      pkt.dts = cue.start;
      pkt.raw_pts = start_ms;
      pkt.raw_dts = start_ms;
      pkt.raw_duration = std::max<std::int64_t>(1, end_ms - start_ms);
      pkt.time_base_num = 1U;
      pkt.time_base_den = 1000U;
      pkt.stream_index = stream_indices[ti];
      pkt.kind = hal::StreamKind::subtitle;
      pkt.is_key_frame = true;
      pkt.bitstream_format = hal::BitstreamFormat::raw_packet;
      if (const core::Status st = muxer.submit_packet(pkt); !st.ok()) return st;
    }
  }
  return {};
}

core::Expected<std::vector<std::filesystem::path>> write_subtitle_sidecars(
    const PreparedSubtitleExport& prepared, const std::filesystem::path& output_path,
    SubtitleSidecarFormat sidecar_format) {
  std::vector<std::filesystem::path> written;
  if (sidecar_format == SubtitleSidecarFormat::none || !prepared.has_active_tracks) return written;
  const auto [text_fmt, ext] = sidecar_spec(sidecar_format);
  if (text_fmt == text::SubtitleFormat::unknown || ext.empty()) {
    return core::ErrorCode::invalid_argument;
  }

  std::unordered_map<std::string, std::size_t> lang_counts;
  for (const PreparedSubtitleTrack& t : prepared.tracks) {
    if (!t.language.empty()) ++lang_counts[t.language];
  }
  const std::filesystem::path dir = output_path.parent_path();
  const std::string stem = core::path_to_utf8(output_path.stem());
  written.reserve(prepared.tracks.size());

  for (const PreparedSubtitleTrack& track : prepared.tracks) {
    auto serialized = text::serialize_subtitle(track.document, text_fmt);
    if (!serialized) return serialized.error();
    std::string filename = stem;
    if (prepared.tracks.size() > 1U) {
      filename.push_back('.');
      filename += sanitize_filename_token(
          (!track.language.empty() && lang_counts[track.language] == 1U) ? track.language
                                                                         : track.track_id);
    }
    filename.append(ext);
    std::filesystem::path target = dir / core::utf8_to_path(filename);
    if (const core::Status st = write_file_atomic(target, serialized.value()); !st.ok()) {
      return st.error();
    }
    written.push_back(std::move(target));
  }
  return written;
}

}  // namespace yacut::editor::detail
