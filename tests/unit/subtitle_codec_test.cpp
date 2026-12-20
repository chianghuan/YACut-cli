// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <chrono>
#include <string>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/text/subtitle_codec.hpp"

namespace {

using std::chrono::milliseconds;
using yacut::core::ErrorCode;
using yacut::text::RgbaColor;
using yacut::text::SubtitleFormat;
using yacut::text::SubtitleParseOptions;
using yacut::text::SubtitleSerializeOptions;
using yacut::text::SubtitleWord;
using yacut::text::WordWrapOptions;
using yacut::text::detect_subtitle_format;
using yacut::text::parse_asr_json;
using yacut::text::parse_ass;
using yacut::text::parse_srt;
using yacut::text::parse_subtitle;
using yacut::text::parse_vtt;
using yacut::text::serialize_ass;
using yacut::text::serialize_srt;
using yacut::text::serialize_subtitle;
using yacut::text::serialize_vtt;
using yacut::text::subtitle_format_name;
using yacut::text::wrap_words_to_cues;

}  // namespace

TEST(SubtitleCodec, DetectsFormatsFromContentAndFilename) {
  EXPECT_EQ(detect_subtitle_format("\xEF\xBB\xBFWEBVTT\n\n00:00:01.000 --> 00:00:02.000\nHi\n"),
            SubtitleFormat::vtt);
  EXPECT_EQ(detect_subtitle_format("1\r\n00:00:01,000 --> 00:00:02,500\r\nHello\r\n"),
            SubtitleFormat::srt);
  EXPECT_EQ(detect_subtitle_format("[Script Info]\nTitle: Demo\n"), SubtitleFormat::ass);
  EXPECT_EQ(detect_subtitle_format("{\"segments\":[]}"), SubtitleFormat::asr_json);
  EXPECT_EQ(detect_subtitle_format("", "captions.srt"), SubtitleFormat::srt);
  EXPECT_EQ(detect_subtitle_format("", "captions.vtt"), SubtitleFormat::vtt);
  EXPECT_EQ(detect_subtitle_format("", "captions.ass"), SubtitleFormat::ass);
  EXPECT_EQ(detect_subtitle_format("", "transcript.json"), SubtitleFormat::asr_json);
  EXPECT_EQ(detect_subtitle_format("plain text", "readme.txt"), SubtitleFormat::unknown);
  EXPECT_EQ(subtitle_format_name(SubtitleFormat::srt), "srt");
  EXPECT_EQ(subtitle_format_name(SubtitleFormat::asr_json), "asr_json");
}

TEST(SubtitleCodec, SrtParseSerializeAndFaultTolerance) {
  const std::string srt =
      "\xEF\xBB\xBF"
      "1\r\n"
      "00:00:01,250 --> 00:00:03,500\r\n"
      "Hello <b>World</b> <font color=\"#FF8800\"><i>Orange</i></font>\r\n"
      "Line 2 <3\r\n"
      "\r\n"
      "MALFORMED BLOCK\r\n"
      "not a timestamp\r\n"
      "\r\n"
      "2\r\n"
      "00:01:05,000 --> 00:01:07,000\r\n"
      "<u>Second</u>\r\n";

  const auto parsed = parse_srt(srt);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed.value().warnings.size(), 1U);
  ASSERT_EQ(parsed.value().document.cues.size(), 2U);

  const auto& c0 = parsed.value().document.cues[0];
  EXPECT_EQ(c0.start, milliseconds{1250});
  EXPECT_EQ(c0.end, milliseconds{3500});
  EXPECT_EQ(c0.text, "Hello World Orange\nLine 2 <3");
  ASSERT_TRUE(c0.spans.size() >= 3U);
  EXPECT_TRUE(c0.spans[1].style.bold);
  EXPECT_EQ(c0.spans[1].text, "World");
  bool found_orange = false;
  for (const auto& sp : c0.spans) {
    if (sp.text == "Orange") {
      found_orange = true;
      EXPECT_TRUE(sp.style.italic);
      ASSERT_TRUE(sp.style.color.has_value());
      EXPECT_EQ(*sp.style.color, (RgbaColor{0xFF, 0x88, 0x00, 0xFF}));
    }
  }
  EXPECT_TRUE(found_orange);

  SubtitleParseOptions strict{};
  strict.fault_tolerant = false;
  const auto strict_res = parse_srt(srt, strict);
  EXPECT_FALSE(strict_res.has_value());
  EXPECT_EQ(strict_res.error(), ErrorCode::decode_failed);

  const auto serialized = serialize_srt(parsed.value().document);
  ASSERT_TRUE(serialized.has_value());
  const auto reparsed = parse_srt(serialized.value());
  ASSERT_TRUE(reparsed.has_value());
  ASSERT_EQ(reparsed.value().document.cues.size(), 2U);
  EXPECT_EQ(reparsed.value().document.cues[0].text, c0.text);
  EXPECT_EQ(reparsed.value().document.cues[1].start, milliseconds{65000});
}

TEST(SubtitleCodec, VttParseAndSerializeWithWordTimestampsAndSettings) {
  const std::string vtt =
      "WEBVTT Demo Title\n"
      "\n"
      "NOTE This is a comment\n"
      "spanning two lines\n"
      "\n"
      "cue-1\n"
      "00:00:01.000 --> 00:00:03.000 align:start position:20% line:15%\n"
      "<v Alice>Hello <00:00:01.500>beautiful <00:00:02.200>world</v>\n"
      "\n"
      "00:04.500 --> 00:06.000\n"
      "Short timestamp\n";

  const auto parsed = parse_vtt(vtt);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed.value().document.title, "Demo Title");
  ASSERT_EQ(parsed.value().document.cues.size(), 2U);

  const auto& c0 = parsed.value().document.cues[0];
  EXPECT_EQ(c0.id, "cue-1");
  EXPECT_EQ(c0.speaker_id, "Alice");
  EXPECT_EQ(c0.text, "Hello beautiful world");
  ASSERT_TRUE(c0.alignment.has_value());
  EXPECT_EQ(*c0.alignment, 7U);
  ASSERT_TRUE(c0.position.has_value());
  EXPECT_TRUE(c0.position->normalized);
  ASSERT_EQ(c0.words.size(), 3U);
  EXPECT_EQ(c0.words[0].text, "Hello");
  EXPECT_EQ(c0.words[0].start, milliseconds{1000});
  EXPECT_EQ(c0.words[0].end, milliseconds{1500});
  EXPECT_EQ(c0.words[1].text, "beautiful");
  EXPECT_EQ(c0.words[1].start, milliseconds{1500});
  EXPECT_EQ(c0.words[2].text, "world");
  EXPECT_EQ(c0.words[2].end, milliseconds{3000});

  const auto& c1 = parsed.value().document.cues[1];
  EXPECT_EQ(c1.start, milliseconds{4500});
  EXPECT_EQ(c1.end, milliseconds{6000});

  SubtitleSerializeOptions ser_opts{};
  ser_opts.emit_word_timestamps = true;
  const auto out = serialize_vtt(parsed.value().document, ser_opts);
  ASSERT_TRUE(out.has_value());
  EXPECT_TRUE(out.value().find("<00:00:01.500>beautiful") != std::string::npos);

  const auto reparsed = parse_vtt(out.value());
  ASSERT_TRUE(reparsed.has_value());
  ASSERT_EQ(reparsed.value().document.cues.size(), 2U);
  ASSERT_EQ(reparsed.value().document.cues[0].words.size(), 3U);
}

TEST(SubtitleCodec, AssParseAndSerializeStylesOverridesAndKaraoke) {
  const std::string ass =
      "[Script Info]\n"
      "Title: Karaoke Demo\n"
      "PlayResX: 1280\n"
      "PlayResY: 720\n"
      "\n"
      "[V4+ Styles]\n"
      "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, "
      "BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, "
      "BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n"
      "Style: Default,Inter,52,&H000088FF,&H00FFFF00,&H80000000,&H00000000,-1,0,0,0,"
      "100,100,0,0,1,3,2,8,20,20,30,1\n"
      "\n"
      "[Events]\n"
      "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
      "Dialogue: 1,0:00:01.00,0:00:03.50,Default,Singer,0,0,0,,{\\an8\\pos(640,120)}"
      "{\\k50}La {\\kf100}la {\\ko100}la, yeah\\Nnext line\n";

  const auto parsed = parse_ass(ass);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed.value().document.title, "Karaoke Demo");
  EXPECT_EQ(parsed.value().document.play_res_x, 1280);
  EXPECT_EQ(parsed.value().document.play_res_y, 720);
  ASSERT_EQ(parsed.value().document.styles.size(), 1U);

  const auto& st = parsed.value().document.styles[0];
  EXPECT_EQ(st.font_family, "Inter");
  EXPECT_TRUE(st.bold);
  EXPECT_EQ(st.alignment, 8U);
  EXPECT_EQ(st.primary_color, (RgbaColor{0xFF, 0x88, 0x00, 0xFF}));
  EXPECT_EQ(st.outline_color, (RgbaColor{0x00, 0x00, 0x00, 0x7F}));

  ASSERT_EQ(parsed.value().document.cues.size(), 1U);
  const auto& cue = parsed.value().document.cues[0];
  EXPECT_EQ(cue.layer, 1);
  EXPECT_EQ(cue.speaker_id, "Singer");
  ASSERT_TRUE(cue.alignment.has_value());
  EXPECT_EQ(*cue.alignment, 8U);
  ASSERT_TRUE(cue.position.has_value());
  EXPECT_EQ(cue.position->x, 640.0);
  EXPECT_EQ(cue.position->y, 120.0);
  EXPECT_EQ(cue.text, "La la la, yeah\nnext line");
  ASSERT_EQ(cue.words.size(), 3U);
  EXPECT_EQ(cue.words[0].start, milliseconds{1000});
  EXPECT_EQ(cue.words[0].end, milliseconds{1500});
  EXPECT_EQ(cue.words[1].start, milliseconds{1500});
  EXPECT_EQ(cue.words[1].end, milliseconds{2500});
  EXPECT_EQ(cue.words[2].start, milliseconds{2500});
  EXPECT_EQ(cue.words[2].end, milliseconds{3500});

  SubtitleSerializeOptions ser_opts{};
  ser_opts.emit_word_timestamps = true;
  const auto serialized = serialize_ass(parsed.value().document, ser_opts);
  ASSERT_TRUE(serialized.has_value());
  EXPECT_TRUE(serialized.value().find("\\an8\\pos(640,120)") != std::string::npos);
  EXPECT_TRUE(serialized.value().find("{\\k50}") != std::string::npos);

  const auto reparsed = parse_ass(serialized.value());
  ASSERT_TRUE(reparsed.has_value());
  ASSERT_EQ(reparsed.value().document.cues.size(), 1U);
  EXPECT_EQ(reparsed.value().document.cues[0].words.size(), 3U);
}

TEST(SubtitleCodec, AsrJsonSegmentsAndFlatWordsAutoSegmentation) {
  const std::string whisper_json = R"({
    "language": "en",
    "segments": [
      {
        "id": 0,
        "start": 0.5,
        "end": 2.0,
        "text": "Hello world",
        "speaker": "SPEAKER_00",
        "words": [
          {"word": "Hello", "start": 0.5, "end": 1.0, "probability": 0.99},
          {"word": "world", "start": 1.1, "end": 2.0, "probability": 0.95}
        ]
      }
    ]
  })";

  const auto parsed = parse_subtitle(whisper_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed.value().document.source_format, SubtitleFormat::asr_json);
  EXPECT_EQ(parsed.value().document.language, "en");
  ASSERT_EQ(parsed.value().document.cues.size(), 1U);
  EXPECT_EQ(parsed.value().document.cues[0].speaker_id, "SPEAKER_00");
  ASSERT_EQ(parsed.value().document.cues[0].words.size(), 2U);
  EXPECT_EQ(parsed.value().document.cues[0].words[0].start, milliseconds{500});

  const auto serialized = serialize_subtitle(parsed.value().document, SubtitleFormat::asr_json);
  ASSERT_TRUE(serialized.has_value());
  const auto reparsed = parse_asr_json(serialized.value());
  ASSERT_TRUE(reparsed.has_value());
  ASSERT_EQ(reparsed.value().document.cues.size(), 1U);
  EXPECT_EQ(reparsed.value().document.cues[0].text, "Hello world");

  const std::string flat_json = R"({
    "language": "zh",
    "words": [
      {"text": "你好", "start_ms": 0, "end_ms": 400, "confidence": 0.9, "speaker_id": "A"},
      {"text": "世界。", "start_ms": 450, "end_ms": 900, "confidence": 0.92, "speaker_id": "A"},
      {"text": "欢迎", "start_ms": 1000, "end_ms": 1400, "confidence": 0.95, "speaker_id": "B"}
    ]
  })";
  const auto flat_res = parse_asr_json(flat_json);
  ASSERT_TRUE(flat_res.has_value());
  ASSERT_EQ(flat_res.value().document.cues.size(), 2U);
  EXPECT_EQ(flat_res.value().document.cues[0].text, "你好世界。");
  EXPECT_EQ(flat_res.value().document.cues[0].speaker_id, "A");
  EXPECT_EQ(flat_res.value().document.cues[1].text, "欢迎");
  EXPECT_EQ(flat_res.value().document.cues[1].speaker_id, "B");

  const auto bad = parse_asr_json("{invalid json");
  EXPECT_FALSE(bad.has_value());
  EXPECT_EQ(bad.error(), ErrorCode::decode_failed);
}

TEST(SubtitleCodec, WrapWordsToCuesRespectsLimits) {
  const std::vector<SubtitleWord> words = {
      {"One", milliseconds{0}, milliseconds{300}, 1.0F, "S1"},
      {"two", milliseconds{350}, milliseconds{600}, 1.0F, "S1"},
      {"three", milliseconds{650}, milliseconds{900}, 1.0F, "S1"},
      {"four", milliseconds{2500}, milliseconds{2800}, 1.0F, "S1"},
  };

  WordWrapOptions opts{};
  opts.max_chars_per_cue = 10;
  opts.max_word_gap = milliseconds{700};
  const auto cues = wrap_words_to_cues(words, opts);
  ASSERT_EQ(cues.size(), 3U);
  EXPECT_EQ(cues[0].text, "One two");
  EXPECT_EQ(cues[1].text, "three");
  EXPECT_EQ(cues[2].text, "four");
}
