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

TEST(SubtitleCodec, Utf16BomTranscodingAndInvalidUtf8Policy) {
  auto encode_utf16 = [](const std::u16string& s, bool big_endian) {
    std::string out;
    out.push_back(static_cast<char>(big_endian ? 0xFE : 0xFF));
    out.push_back(static_cast<char>(big_endian ? 0xFF : 0xFE));
    for (char16_t u : s) {
      const char hi = static_cast<char>((u >> 8) & 0xFF);
      const char lo = static_cast<char>(u & 0xFF);
      out.push_back(big_endian ? hi : lo);
      out.push_back(big_endian ? lo : hi);
    }
    return out;
  };

  // UTF-16 LE & BE with ASCII + CJK ("你好") + surrogate pair emoji (U+1F600).
  const std::u16string srt_u16 =
      u"1\n00:00:01,000 --> 00:00:02,000\nHi \u4F60\u597D \U0001F600\n";
  for (bool be : {false, true}) {
    const std::string raw = encode_utf16(srt_u16, be);
    EXPECT_EQ(detect_subtitle_format(raw), SubtitleFormat::srt);
    const auto parsed = parse_srt(raw);
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed.value().document.cues.size(), 1U);
    EXPECT_EQ(parsed.value().document.cues[0].text, "Hi \xE4\xBD\xA0\xE5\xA5\xBD \xF0\x9F\x98\x80");
  }

  // Lone high surrogate in UTF-16: fail strict, replace with U+FFFD fault-tolerant.
  std::u16string bad_u16 = u"1\n00:00:01,000 --> 00:00:02,000\nA";
  bad_u16.push_back(static_cast<char16_t>(0xD800));
  bad_u16 += u"B\n";
  const std::string bad_u16_le = encode_utf16(bad_u16, false);
  SubtitleParseOptions strict{};
  strict.fault_tolerant = false;
  const auto bad_u16_strict = parse_srt(bad_u16_le, strict);
  ASSERT_FALSE(bad_u16_strict.has_value());
  EXPECT_EQ(bad_u16_strict.error(), ErrorCode::invalid_argument);
  const auto bad_u16_tol = parse_srt(bad_u16_le);
  ASSERT_TRUE(bad_u16_tol.has_value());
  EXPECT_FALSE(bad_u16_tol.value().warnings.empty());
  EXPECT_EQ(bad_u16_tol.value().document.cues[0].text, "A\xEF\xBF\xBD" "B");

  // Invalid UTF-8 (overlong C0 AF, UTF-8 surrogate ED A0 80, >U+10FFFF F4 90 80 80).
  const std::string bad_utf8 =
      "1\n00:00:01,000 --> 00:00:02,000\nX\xC0\xAFY\xED\xA0\x80Z\n";
  const auto bad_utf8_strict = parse_srt(bad_utf8, strict);
  ASSERT_FALSE(bad_utf8_strict.has_value());
  EXPECT_EQ(bad_utf8_strict.error(), ErrorCode::invalid_argument);
  const auto bad_utf8_tol = parse_srt(bad_utf8);
  ASSERT_TRUE(bad_utf8_tol.has_value());
  EXPECT_FALSE(bad_utf8_tol.value().warnings.empty());
  EXPECT_TRUE(bad_utf8_tol.value().document.cues[0].text.find("\xEF\xBF\xBD") != std::string::npos);
  const auto asr_out = serialize_subtitle(bad_utf8_tol.value().document, SubtitleFormat::asr_json);
  ASSERT_TRUE(asr_out.has_value());
}

TEST(SubtitleCodec, UniformEndLeStartPolicyAcrossAllFormats) {
  SubtitleParseOptions strict{};
  strict.fault_tolerant = false;

  const std::string srt_neg = "1\n00:00:03,000 --> 00:00:01,000\nNeg\n\n"
                              "2\n00:00:02,000 --> 00:00:02,000\nZero\n\n"
                              "3\n00:00:04,000 --> 00:00:05,000\nGood\n";
  const std::string vtt_neg = "WEBVTT\n\n00:00:03.000 --> 00:00:01.000\nNeg\n\n"
                              "00:00:02.000 --> 00:00:02.000\nZero\n\n"
                              "00:00:04.000 --> 00:00:05.000\nGood\n";
  const std::string ass_neg =
      "[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
      "Dialogue: 0,0:00:03.00,0:00:01.00,Default,,0,0,0,,Neg\n"
      "Dialogue: 0,0:00:02.00,0:00:02.00,Default,,0,0,0,,Zero\n"
      "Dialogue: 0,0:00:04.00,0:00:05.00,Default,,0,0,0,,Good\n";
  const std::string asr_neg = R"({"segments":[
      {"start":3.0,"end":1.0,"text":"Neg"},
      {"start":2.0,"end":2.0,"text":"Zero"},
      {"start":4.0,"end":5.0,"text":"Good"}]})";

  for (const auto& [fmt, text] : std::vector<std::pair<SubtitleFormat, std::string>>{
           {SubtitleFormat::srt, srt_neg},
           {SubtitleFormat::vtt, vtt_neg},
           {SubtitleFormat::ass, ass_neg},
           {SubtitleFormat::asr_json, asr_neg}}) {
    const auto strict_res = parse_subtitle(text, fmt, strict);
    ASSERT_FALSE(strict_res.has_value());
    EXPECT_EQ(strict_res.error(), ErrorCode::invalid_argument);

    const auto tol_res = parse_subtitle(text, fmt);
    ASSERT_TRUE(tol_res.has_value());
    ASSERT_EQ(tol_res.value().document.cues.size(), 1U);
    EXPECT_EQ(tol_res.value().document.cues[0].text, "Good");
    bool found_zero_warn = false;
    for (const auto& w : tol_res.value().warnings) {
      if (w.find("zero_duration_cue") != std::string::npos) found_zero_warn = true;
    }
    EXPECT_TRUE(found_zero_warn);
  }
}

TEST(SubtitleCodec, AssDefaultsOverridesEscapesSpansAndCjkKaraoke) {
  // Omitted PlayRes defaults to 384x288; ScaledBorderAndShadow & WrapStyle preserved.
  const std::string ass =
      "[Script Info]\n"
      "ScaledBorderAndShadow: no\n"
      "WrapStyle: 2\n\n"
      "[V4+ Styles]\n"
      "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, "
      "BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, "
      "BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n"
      "Style: Default,Inter,40,&H00FFFFFF,&H0000FFFF,&H00000000,&H00000000,-1,0,0,0,"
      "100,100,0,0,1,2,1,2,10,10,10,1\n"
      "Style: Alt,Roboto,30,&H0000FF00,&H0000FFFF,&H00000000,&H00000000,0,-1,0,0,"
      "100,100,0,0,1,2,1,2,10,10,10,1\n\n"
      "[Events]\n"
      "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
      "Dialogue: 0,0:00:01.00,0:00:03.00,Default,,0,0,0,,Base{\\b400\\fnMono\\fs24}Thin"
      "{\\b700}Heavy{\\rAlt}Alt\\h\\{lit\\}\\nL2\n"
      "Dialogue: 0,0:00:04.00,0:00:06.00,Default,,0,0,0,,{\\k50}你好{\\k50}世界\n";

  const auto parsed = parse_ass(ass);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed.value().document.play_res_x, 384);
  EXPECT_EQ(parsed.value().document.play_res_y, 288);
  EXPECT_FALSE(parsed.value().document.scaled_border_and_shadow);
  EXPECT_EQ(parsed.value().document.wrap_style, 2);
  ASSERT_EQ(parsed.value().document.cues.size(), 2U);

  const auto& c0 = parsed.value().document.cues[0];
  EXPECT_EQ(c0.text, "BaseThinHeavyAlt\xC2\xA0{lit}\nL2");
  ASSERT_TRUE(c0.spans.size() >= 4U);
  EXPECT_TRUE(c0.spans[0].style.bold);  // inherited from Default style
  EXPECT_FALSE(c0.spans[1].style.bold);  // \b400
  ASSERT_TRUE(c0.spans[1].style.font_family.has_value());
  EXPECT_EQ(*c0.spans[1].style.font_family, "Mono");
  ASSERT_TRUE(c0.spans[1].style.font_size.has_value());
  EXPECT_EQ(*c0.spans[1].style.font_size, 24.0);
  EXPECT_TRUE(c0.spans[2].style.bold);  // \b700
  EXPECT_TRUE(c0.spans[3].style.italic);  // \rAlt

  SubtitleSerializeOptions ser_opts{};
  ser_opts.emit_word_timestamps = true;
  ser_opts.emit_inline_tags = true;
  const auto serialized = serialize_ass(parsed.value().document, ser_opts);
  ASSERT_TRUE(serialized.has_value());
  EXPECT_TRUE(serialized.value().find("ScaledBorderAndShadow: no") != std::string::npos);
  EXPECT_TRUE(serialized.value().find("WrapStyle: 2") != std::string::npos);
  EXPECT_TRUE(serialized.value().find("\\{lit\\}") != std::string::npos);
  EXPECT_TRUE(serialized.value().find("\\h") != std::string::npos);
  // CJK karaoke words must not get an injected ASCII space.
  EXPECT_TRUE(serialized.value().find("{\\k50}你好{\\k50}世界") != std::string::npos);

  const auto reparsed = parse_ass(serialized.value());
  ASSERT_TRUE(reparsed.has_value());
  EXPECT_EQ(reparsed.value().document.cues[0].text, c0.text);
  EXPECT_EQ(reparsed.value().document.cues[1].text, "你好世界");
}

TEST(SubtitleCodec, VttAndSrtRoundTripEntitiesSettingsSpansAndEscaping) {
  const std::string vtt =
      "WEBVTT\n\n"
      "00:00:01.000 --> 00:00:03.000 vertical:rl region:r1 align:start size:80% "
      "position:20%,line-left line:-1,end\n"
      "<v Bob>A &amp; B &lt;3&gt; &nbsp;&lrm;&rlm; <unknown> <b>bold</b></v>\n";
  const auto parsed = parse_vtt(vtt);
  ASSERT_TRUE(parsed.has_value());
  ASSERT_EQ(parsed.value().document.cues.size(), 1U);
  const auto& c = parsed.value().document.cues[0];
  EXPECT_EQ(c.vtt_vertical, "rl");
  EXPECT_EQ(c.vtt_region, "r1");
  ASSERT_TRUE(c.vtt_size.has_value());
  EXPECT_EQ(*c.vtt_size, 80.0);
  ASSERT_TRUE(c.vtt_line_number.has_value());
  EXPECT_EQ(*c.vtt_line_number, -1);
  EXPECT_EQ(c.vtt_line_align, "end");
  EXPECT_EQ(c.vtt_position_align, "line-left");
  EXPECT_EQ(c.speaker_id, "Bob");
  EXPECT_TRUE(c.text.find("A & B <3>") != std::string::npos);
  EXPECT_TRUE(c.text.find("\xC2\xA0\xE2\x80\x8E\xE2\x80\x8F") != std::string::npos);
  EXPECT_TRUE(c.text.find("<unknown>") != std::string::npos);

  // Round-trip spans, settings, and escaping of "-->" & "\n\n".
  auto doc = parsed.value().document;
  yacut::text::SubtitleCue tricky{};
  tricky.start = milliseconds{4000};
  tricky.end = milliseconds{6000};
  tricky.speaker_id = "Alice";
  tricky.text = "a --> b\n\nc";
  tricky.words = {{"Hi", milliseconds{4000}, milliseconds{5000}, 1.0F, "Alice"},
                  {"there", milliseconds{5000}, milliseconds{6000}, 1.0F, "Alice"}};
  doc.cues.push_back(tricky);

  SubtitleSerializeOptions ser_opts{};
  ser_opts.emit_word_timestamps = true;
  const auto out_vtt = serialize_vtt(doc, ser_opts);
  ASSERT_TRUE(out_vtt.has_value());
  EXPECT_TRUE(out_vtt.value().find("vertical:rl") != std::string::npos);
  EXPECT_TRUE(out_vtt.value().find("line:-1,end") != std::string::npos);
  EXPECT_TRUE(out_vtt.value().find("<b>bold</b>") != std::string::npos);
  EXPECT_TRUE(out_vtt.value().find("<v Alice>Hi <00:00:05.000>there</v>") != std::string::npos);

  // Without word timestamps, tricky cue's "-->" & "\n\n" must be escaped so reparsing keeps 2 cues.
  ser_opts.emit_word_timestamps = false;
  const auto out_vtt2 = serialize_vtt(doc, ser_opts);
  ASSERT_TRUE(out_vtt2.has_value());
  EXPECT_TRUE(out_vtt2.value().find("--&gt;") != std::string::npos);
  const auto reparsed = parse_vtt(out_vtt2.value());
  ASSERT_TRUE(reparsed.has_value());
  ASSERT_EQ(reparsed.value().document.cues.size(), 2U);

  // SRT strikeout round-trip.
  const std::string srt_strike = "1\n00:00:01,000 --> 00:00:02,000\n<s>struck</s>\n";
  const auto srt_p = parse_srt(srt_strike);
  ASSERT_TRUE(srt_p.has_value());
  ASSERT_EQ(srt_p.value().document.cues[0].spans.size(), 1U);
  EXPECT_TRUE(srt_p.value().document.cues[0].spans[0].style.strikeout);
  const auto srt_s = serialize_srt(srt_p.value().document);
  ASSERT_TRUE(srt_s.has_value());
  EXPECT_TRUE(srt_s.value().find("<s>struck</s>") != std::string::npos);
}

TEST(SubtitleCodec, AsrJsonIntegerSpeakerSegmentRewrapAndScriptSpacing) {
  // Integer speaker IDs + multi-speaker segment routed through wrap_words_to_cues + accented Latin.
  const std::string asr = R"({
    "language": "fr",
    "segments": [
      {
        "start": 0.0,
        "end": 3.0,
        "speaker": 0,
        "words": [
          {"word": "café", "start": 0.0, "end": 0.5, "speaker": 0},
          {"word": "au", "start": 0.5, "end": 1.0, "speaker": 0},
          {"word": "lait", "start": 1.0, "end": 1.5, "speaker": 0},
          {"word": "merci", "start": 1.6, "end": 2.5, "speaker": 1}
        ]
      },
      {
        "start": 4.0,
        "end": 5.0,
        "speaker": 2,
        "words": [
          {"word": "你好", "start": 4.0, "end": 4.5},
          {"word": "世界", "start": 4.5, "end": 5.0}
        ]
      }
    ]
  })";
  const auto parsed = parse_asr_json(asr);
  ASSERT_TRUE(parsed.has_value());
  ASSERT_EQ(parsed.value().document.cues.size(), 3U);
  EXPECT_EQ(parsed.value().document.cues[0].speaker_id, "0");
  EXPECT_EQ(parsed.value().document.cues[0].text, "café au lait");
  EXPECT_EQ(parsed.value().document.cues[1].speaker_id, "1");
  EXPECT_EQ(parsed.value().document.cues[1].text, "merci");
  EXPECT_EQ(parsed.value().document.cues[2].speaker_id, "2");
  EXPECT_EQ(parsed.value().document.cues[2].text, "你好世界");
}
