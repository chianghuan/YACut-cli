// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "support/test_framework.hpp"

#include <ft2build.h>
#include FT_FREETYPE_H

#include <hb.h>
#include <hb-ft.h>

#include <SheenBidi/SheenBidi.h>

#include <graphemebreak.h>
#include <linebreak.h>
#include <wordbreak.h>

#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace {

std::string find_system_ttf_font() {
  static constexpr const char* kCandidates[] = {
#if defined(_WIN32)
      "C:/Windows/Fonts/arial.ttf",
      "C:/Windows/Fonts/segoeui.ttf",
      "C:/Windows/Fonts/tahoma.ttf",
#elif defined(__APPLE__)
      "/System/Library/Fonts/Helvetica.ttc",
      "/System/Library/Fonts/Supplemental/Arial.ttf",
#else
      "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
      "/usr/share/fonts/TTF/DejaVuSans.ttf",
      "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
#endif
  };
  for (const char* path : kCandidates) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec)) {
      return path;
    }
  }
  return {};
}

}  // namespace

TEST(FontInfraSmoke, FreeTypeInitAndVersion) {
  FT_Library ft_lib = nullptr;
  ASSERT_EQ(FT_Init_FreeType(&ft_lib), 0);
  ASSERT_TRUE(ft_lib != nullptr);

  FT_Int major = 0;
  FT_Int minor = 0;
  FT_Int patch = 0;
  FT_Library_Version(ft_lib, &major, &minor, &patch);
  EXPECT_EQ(major, 2);
  EXPECT_EQ(minor, 14);
  EXPECT_EQ(patch, 3);

  EXPECT_EQ(FT_Done_FreeType(ft_lib), 0);
}

TEST(FontInfraSmoke, HarfBuzzBufferAndFreeTypeBridge) {
  const char* hb_ver = hb_version_string();
  ASSERT_TRUE(hb_ver != nullptr);
  EXPECT_TRUE(std::strlen(hb_ver) > 0);

  // Mixed Latin + CJK UTF-8 shaping smoke test (headless-safe via empty font).
  const std::string text = "Hello \xE4\xB8\x96\xE7\x95\x8C";  // "Hello 世界"
  hb_buffer_t* buf = hb_buffer_create();
  ASSERT_TRUE(hb_buffer_allocation_successful(buf) != 0);

  hb_buffer_add_utf8(buf, text.data(), static_cast<int>(text.size()), 0,
                     static_cast<int>(text.size()));
  hb_buffer_guess_segment_properties(buf);

  hb_shape(hb_font_get_empty(), buf, nullptr, 0);

  unsigned int glyph_count = 0;
  const hb_glyph_info_t* infos = hb_buffer_get_glyph_infos(buf, &glyph_count);
  const hb_glyph_position_t* positions = hb_buffer_get_glyph_positions(buf, &glyph_count);
  ASSERT_TRUE(infos != nullptr);
  ASSERT_TRUE(positions != nullptr);
  EXPECT_EQ(glyph_count, 8u);  // H e l l o ' ' 世 界

  hb_buffer_destroy(buf);

  // Exercise the hb-ft bridge if a system font is present (skipped gracefully on headless CI).
  const std::string font_path = find_system_ttf_font();
  if (!font_path.empty()) {
    FT_Library ft_lib = nullptr;
    ASSERT_EQ(FT_Init_FreeType(&ft_lib), 0);
    FT_Face ft_face = nullptr;
    if (FT_New_Face(ft_lib, font_path.c_str(), 0, &ft_face) == 0 && ft_face != nullptr) {
      ASSERT_EQ(FT_Set_Char_Size(ft_face, 0, 16 * 64, 72, 72), 0);
      hb_font_t* hb_font = hb_ft_font_create_referenced(ft_face);
      ASSERT_TRUE(hb_font != nullptr);

      hb_buffer_t* ft_buf = hb_buffer_create();
      const char* sample = "Hello";
      hb_buffer_add_utf8(ft_buf, sample, -1, 0, -1);
      hb_buffer_guess_segment_properties(ft_buf);
      hb_shape(hb_font, ft_buf, nullptr, 0);

      unsigned int ft_glyph_count = 0;
      const hb_glyph_info_t* ft_infos = hb_buffer_get_glyph_infos(ft_buf, &ft_glyph_count);
      const hb_glyph_position_t* ft_pos = hb_buffer_get_glyph_positions(ft_buf, &ft_glyph_count);
      ASSERT_TRUE(ft_infos != nullptr);
      ASSERT_TRUE(ft_pos != nullptr);
      EXPECT_EQ(ft_glyph_count, 5u);
      EXPECT_TRUE(ft_pos[0].x_advance > 0);

      hb_buffer_destroy(ft_buf);
      hb_font_destroy(hb_font);
      FT_Done_Face(ft_face);
    }
    EXPECT_EQ(FT_Done_FreeType(ft_lib), 0);
  }
}

TEST(FontInfraSmoke, SheenBidiMixedLtrRtlRuns) {
  // "Hello مرحبا World" in UTF-8
  const std::string bidi_text =
      "Hello \xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 World";

  SBCodepointSequence sequence{};
  sequence.stringEncoding = SBStringEncodingUTF8;
  sequence.stringBuffer = const_cast<char*>(bidi_text.data());
  sequence.stringLength = bidi_text.size();

  SBAlgorithmRef algo = SBAlgorithmCreate(&sequence);
  ASSERT_TRUE(algo != nullptr);

  SBParagraphRef para =
      SBAlgorithmCreateParagraph(algo, 0, sequence.stringLength, SBLevelDefaultLTR);
  ASSERT_TRUE(para != nullptr);
  EXPECT_EQ(SBParagraphGetBaseLevel(para), static_cast<SBLevel>(0));

  const SBUInteger para_len = SBParagraphGetLength(para);
  EXPECT_EQ(para_len, sequence.stringLength);

  SBLineRef line = SBParagraphCreateLine(para, 0, para_len);
  ASSERT_TRUE(line != nullptr);

  const SBUInteger run_count = SBLineGetRunCount(line);
  const SBRun* runs = SBLineGetRunsPtr(line);
  ASSERT_TRUE(runs != nullptr);
  EXPECT_TRUE(run_count >= 3u);

  bool saw_ltr = false;
  bool saw_rtl = false;
  for (SBUInteger i = 0; i < run_count; ++i) {
    if ((runs[i].level & 1u) == 0u) {
      saw_ltr = true;
    } else {
      saw_rtl = true;
    }
  }
  EXPECT_TRUE(saw_ltr);
  EXPECT_TRUE(saw_rtl);

  SBLineRelease(line);
  SBParagraphRelease(para);
  SBAlgorithmRelease(algo);
}

TEST(FontInfraSmoke, LibunibreakLineWordGraphemeCjkLatin) {
  init_linebreak();
  init_wordbreak();
  init_graphemebreak();

  // "Hello 世界" in UTF-8 (12 bytes: 6 ASCII + two 3-byte CJK ideographs)
  const std::string text = "Hello \xE4\xB8\x96\xE7\x95\x8C";
  const auto* utf8 = reinterpret_cast<const utf8_t*>(text.data());
  const size_t len = text.size();

  std::vector<char> line_brks(len, 0);
  set_linebreaks_utf8(utf8, len, "zh", line_brks.data());
  // No break inside "Hello", break allowed after space (byte 5) and between CJK chars (byte 8),
  // and end-of-input on non-EOL char is INDETERMINATE.
  EXPECT_EQ(line_brks[0], static_cast<char>(LINEBREAK_NOBREAK));
  EXPECT_EQ(line_brks[5], static_cast<char>(LINEBREAK_ALLOWBREAK));
  EXPECT_EQ(line_brks[8], static_cast<char>(LINEBREAK_ALLOWBREAK));
  EXPECT_EQ(line_brks[len - 1], static_cast<char>(LINEBREAK_INDETERMINATE));

  std::vector<char> word_brks(len, 0);
  set_wordbreaks_utf8(utf8, len, "zh", word_brks.data());
  // Word break after "Hello" (byte 4), after space (byte 5), and after each CJK char.
  EXPECT_EQ(word_brks[4], static_cast<char>(WORDBREAK_BREAK));
  EXPECT_EQ(word_brks[5], static_cast<char>(WORDBREAK_BREAK));
  EXPECT_EQ(word_brks[8], static_cast<char>(WORDBREAK_BREAK));

  std::vector<char> grapheme_brks(len, 0);
  set_graphemebreaks_utf8(utf8, len, "zh", grapheme_brks.data());
  // Inside a 3-byte UTF-8 sequence (bytes 6,7 for 世), continuation bytes are INSIDECHAR,
  // and byte 8 (last byte of 世) ends the grapheme cluster.
  EXPECT_EQ(grapheme_brks[6], static_cast<char>(GRAPHEMEBREAK_INSIDEACHAR));
  EXPECT_EQ(grapheme_brks[8], static_cast<char>(GRAPHEMEBREAK_BREAK));
  EXPECT_EQ(grapheme_brks[len - 1], static_cast<char>(GRAPHEMEBREAK_BREAK));
}
