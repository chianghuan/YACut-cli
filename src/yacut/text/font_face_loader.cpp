// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/text/font_registry_internal.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <utility>

#include <hb.h>
#include <hb-ot.h>

#include "yacut/core/platform/atomic_file.hpp"

namespace yacut::text {
namespace {

std::atomic<std::uint64_t> g_next_face_cache_id{1};

std::uint16_t read_be16(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8U) |
                                    static_cast<std::uint16_t>(p[1]));
}

void destroy_shared_buffer_cb(void* user_data) {
  delete static_cast<std::shared_ptr<const FontBuffer>*>(user_data);
}

std::string fetch_hb_name(hb_face_t* face, hb_ot_name_id_t name_id) {
  unsigned int len = 0;
  len = hb_ot_name_get_utf8(face, name_id, HB_LANGUAGE_INVALID, &len, nullptr);
  if (len == 0) {
    return {};
  }
  std::string buf(len + 1U, '\0');
  unsigned int cap = static_cast<unsigned int>(buf.size());
  const unsigned int actual =
      hb_ot_name_get_utf8(face, name_id, HB_LANGUAGE_INVALID, &cap, buf.data());
  buf.resize(actual);
  return buf;
}

std::string read_hb_family_name(hb_face_t* face) {
  std::string name = fetch_hb_name(face, HB_OT_NAME_ID_TYPOGRAPHIC_FAMILY);
  if (name.empty()) {
    name = fetch_hb_name(face, HB_OT_NAME_ID_FONT_FAMILY);
  }
  return name;
}

std::string read_hb_postscript_name(hb_face_t* face) {
  return fetch_hb_name(face, HB_OT_NAME_ID_POSTSCRIPT_NAME);
}

void extract_os2_metrics(hb_face_t* face, std::uint16_t& weight, bool& italic) {
  hb_blob_t* os2 = hb_face_reference_table(face, HB_TAG('O', 'S', '/', '2'));
  if (os2 != nullptr) {
    unsigned int len = 0;
    const char* raw = hb_blob_get_data(os2, &len);
    if (raw != nullptr && len >= 64U) {
      const auto* bytes = reinterpret_cast<const std::uint8_t*>(raw);
      const std::uint16_t w = read_be16(bytes + 4);
      if (w >= 100 && w <= 1000) {
        weight = w;
      }
      const std::uint16_t fs_selection = read_be16(bytes + 62);
      italic = (fs_selection & 0x0001U) != 0U;
    }
    hb_blob_destroy(os2);
  }
}

bool face_has_color_tables(hb_face_t* face) {
  hb_blob_t* colr = hb_face_reference_table(face, HB_TAG('C', 'O', 'L', 'R'));
  const bool has_colr = colr != nullptr && hb_blob_get_length(colr) > 0;
  if (colr != nullptr) {
    hb_blob_destroy(colr);
  }
  return has_colr;
}

bool face_has_scalable_outlines(hb_face_t* face) {
  static constexpr hb_tag_t kScalableTables[] = {
      HB_TAG('g', 'l', 'y', 'f'),
      HB_TAG('C', 'F', 'F', ' '),
      HB_TAG('C', 'F', 'F', '2'),
      HB_TAG('C', 'O', 'L', 'R'),
  };
  for (const hb_tag_t tag : kScalableTables) {
    hb_blob_t* tbl = hb_face_reference_table(face, tag);
    const bool present = (tbl != nullptr && hb_blob_get_length(tbl) > 0U);
    if (tbl != nullptr) {
      hb_blob_destroy(tbl);
    }
    if (present) {
      return true;
    }
  }
  return false;
}

}  // namespace

struct FontFaceHandle::Impl {
  FontFaceMetadata meta;
  std::shared_ptr<const FontBuffer> buffer;
  hb_blob_t* hb_blob = nullptr;
  hb_face_t* hb_face = nullptr;
  hb_font_t* hb_font = nullptr;
  std::uint64_t cache_id = 0;

  ~Impl() {
    if (hb_font != nullptr) hb_font_destroy(hb_font);
    if (hb_face != nullptr) hb_face_destroy(hb_face);
    if (hb_blob != nullptr) hb_blob_destroy(hb_blob);
  }
};

FontFaceHandle::FontFaceHandle(std::shared_ptr<const Impl> impl) noexcept
    : impl_(std::move(impl)) {}

const FontFaceMetadata& FontFaceHandle::metadata() const noexcept {
  static const FontFaceMetadata kEmpty{};
  return impl_ ? impl_->meta : kEmpty;
}

std::shared_ptr<const FontBuffer> FontFaceHandle::buffer() const noexcept {
  return impl_ ? impl_->buffer : nullptr;
}

bool FontFaceHandle::has_glyph(char32_t codepoint) const noexcept {
  return nominal_glyph(codepoint) != 0U;
}

std::uint32_t FontFaceHandle::nominal_glyph(char32_t codepoint) const noexcept {
  if (!impl_ || impl_->hb_font == nullptr) {
    return 0U;
  }
  hb_codepoint_t gid = 0;
  if (hb_font_get_nominal_glyph(impl_->hb_font, static_cast<hb_codepoint_t>(codepoint), &gid) ==
      0) {
    return 0U;
  }
  return gid;
}

const void* FontFaceHandle::raw_hb_face() const noexcept {
  return impl_ ? impl_->hb_face : nullptr;
}

const void* FontFaceHandle::raw_hb_font() const noexcept {
  return impl_ ? impl_->hb_font : nullptr;
}

std::uint64_t FontFaceHandle::cache_key_id() const noexcept {
  return impl_ ? impl_->cache_id : 0U;
}

namespace detail {

std::string ascii_lower(std::string_view s) {
  std::string out(s);
  for (char& ch : out) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return out;
}

bool has_woff2_extension(std::string_view path) {
  const std::string lower = ascii_lower(path);
  return lower.size() >= 6 && lower.compare(lower.size() - 6, 6, ".woff2") == 0;
}

bool has_woff2_magic(const FontBuffer& bytes) noexcept {
  return bytes.size() >= 4 && bytes[0] == 'w' && bytes[1] == 'O' && bytes[2] == 'F' &&
         bytes[3] == '2';
}

bool is_supported_font_extension(std::string_view ext_lower) noexcept {
  return ext_lower == ".ttf" || ext_lower == ".otf" || ext_lower == ".ttc" ||
         ext_lower == ".otc" || ext_lower == ".woff";
}

bool is_cjk_codepoint(char32_t cp) noexcept {
  return (cp >= 0x3000U && cp <= 0x9FFFU) || (cp >= 0xAC00U && cp <= 0xD7AFU) ||
         (cp >= 0xF900U && cp <= 0xFAFFU) || (cp >= 0xFF00U && cp <= 0xFFEFU) ||
         (cp >= 0x20000U && cp <= 0x2FA1FU);
}

bool is_emoji_like_codepoint(char32_t cp) noexcept {
  return (cp >= 0x1F300U && cp <= 0x1FAFFU) || (cp >= 0x2600U && cp <= 0x27BFU);
}

core::Expected<FontBuffer> read_font_file_disk(std::string_view path_utf8) {
  if (has_woff2_extension(path_utf8)) {
    return core::ErrorCode::unsupported_format;
  }
  const std::filesystem::path fs_path = core::utf8_to_path(path_utf8);
  std::error_code ec;
  if (!std::filesystem::is_regular_file(fs_path, ec) || ec) {
    return core::ErrorCode::container_open_failed;
  }
  const std::uint64_t fsize = std::filesystem::file_size(fs_path, ec);
  if (ec || fsize == 0 || fsize > FontRegistry::kMaxFontFileBytes) {
    return core::ErrorCode::invalid_argument;
  }
  std::ifstream in(fs_path, std::ios::binary);
  if (!in.is_open()) {
    return core::ErrorCode::container_open_failed;
  }
  FontBuffer buf(static_cast<std::size_t>(fsize));
  in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(fsize));
  if (!in || static_cast<std::uint64_t>(in.gcount()) != fsize) {
    return core::ErrorCode::container_read_failed;
  }
  if (has_woff2_magic(buf)) {
    return core::ErrorCode::unsupported_format;
  }
  return buf;
}

core::Expected<std::vector<FontFaceHandle>> build_faces_from_buffer(
    const std::string& font_id, const std::shared_ptr<const FontBuffer>& buffer) {
  if (!buffer || buffer->empty()) {
    return core::ErrorCode::invalid_argument;
  }
  if (has_woff2_magic(*buffer)) {
    return core::ErrorCode::unsupported_format;
  }

  auto* holder = new std::shared_ptr<const FontBuffer>(buffer);
  hb_blob_t* blob = hb_blob_create(reinterpret_cast<const char*>(buffer->data()),
                                   static_cast<unsigned int>(buffer->size()),
                                   HB_MEMORY_MODE_READONLY, holder, destroy_shared_buffer_cb);
  if (blob == nullptr || hb_blob_get_length(blob) == 0U) {
    if (blob != nullptr) hb_blob_destroy(blob);
    return core::ErrorCode::decode_failed;
  }
  hb_blob_make_immutable(blob);

  const unsigned int num_faces = std::max(1U, hb_face_count(blob));
  std::vector<FontFaceHandle> handles;
  handles.reserve(num_faces);

  for (unsigned int idx = 0; idx < num_faces; ++idx) {
    hb_face_t* face = hb_face_create(blob, idx);
    if (face == nullptr || hb_face_get_glyph_count(face) == 0U) {
      if (face != nullptr) hb_face_destroy(face);
      continue;
    }
    hb_face_make_immutable(face);

    hb_font_t* font = hb_font_create(face);
    hb_ot_font_set_funcs(font);
    const unsigned int upem = std::max(1U, hb_face_get_upem(face));
    hb_font_set_scale(font, static_cast<int>(upem), static_cast<int>(upem));
    hb_font_make_immutable(font);

    auto impl = std::make_shared<FontFaceHandle::Impl>();
    impl->buffer = buffer;
    impl->hb_blob = hb_blob_reference(blob);
    impl->hb_face = face;
    impl->hb_font = font;
    impl->cache_id = g_next_face_cache_id.fetch_add(1U, std::memory_order_relaxed);
    impl->meta.font_id = font_id;
    impl->meta.face_index = idx;
    impl->meta.num_faces_in_collection = num_faces;
    impl->meta.family_name = read_hb_family_name(face);
    impl->meta.postscript_name = read_hb_postscript_name(face);
    impl->meta.units_per_em = static_cast<std::uint16_t>(std::min(upem, 65535U));
    extract_os2_metrics(face, impl->meta.weight, impl->meta.italic);
    impl->meta.has_color_table = face_has_color_tables(face);
    impl->meta.has_scalable_glyphs = face_has_scalable_outlines(face);
    impl->meta.is_variable = hb_ot_var_has_data(face) != 0;

    if (impl->meta.is_variable) {
      unsigned int axis_count = hb_ot_var_get_axis_count(face);
      std::vector<hb_ot_var_axis_info_t> axes(axis_count);
      hb_ot_var_get_axis_infos(face, 0, &axis_count, axes.data());
      impl->meta.var_axes.reserve(axis_count);
      for (unsigned int a = 0; a < axis_count; ++a) {
        impl->meta.var_axes.push_back(FontVarAxisInfo{
            axes[a].tag, axes[a].min_value, axes[a].default_value, axes[a].max_value});
      }
    }

    handles.emplace_back(std::move(impl));
  }

  hb_blob_destroy(blob);
  if (handles.empty()) {
    return core::ErrorCode::decode_failed;
  }
  return handles;
}

}  // namespace detail
}  // namespace yacut::text
