// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/color_math.hpp"
#include "yacut/effect/effect_evaluator.hpp"
#include "yacut/effect/effect_manifest.hpp"
#include "yacut/effect/effect_package.hpp"
#include "yacut/effect/sha256.hpp"
#include "yacut/effect/spirv_validator.hpp"

namespace {

using yacut::core::AnimValueType;
using yacut::core::ColorRGBA;
using yacut::core::ErrorCode;
using yacut::core::EvaluatedValue;
using yacut::core::Vec2;
using yacut::core::Vec3;
using yacut::core::Vec4;
using yacut::effect::DirectUniformEvaluator;
using yacut::effect::EffectEvalPlan;
using yacut::effect::EffectKind;
using yacut::effect::EffectManifest;
using yacut::effect::EffectPackage;
using yacut::effect::EffectPackageRegistry;
using yacut::effect::EvaluatedArgs;
using yacut::effect::NamedEvaluatedArg;
using yacut::effect::SamplerAddress;
using yacut::effect::SamplerFilter;
using yacut::effect::Sha256;
using yacut::effect::SystemUniforms;
using yacut::effect::TextureColorMode;
using yacut::effect::TextureSource;
using yacut::effect::UniformFieldType;

// ---- 最小 SPIR-V 二进制构造器（用于单测验证门禁规则） --------------------

void append_le32(std::vector<std::byte>& out, std::uint32_t v) {
  out.push_back(static_cast<std::byte>(v & 0xFFU));
  out.push_back(static_cast<std::byte>((v >> 8U) & 0xFFU));
  out.push_back(static_cast<std::byte>((v >> 16U) & 0xFFU));
  out.push_back(static_cast<std::byte>((v >> 24U) & 0xFFU));
}

void append_le16(std::vector<std::byte>& out, std::uint16_t v) {
  const auto uv = static_cast<std::uint32_t>(v);
  out.push_back(static_cast<std::byte>(uv & 0xFFU));
  out.push_back(static_cast<std::byte>((uv >> 8U) & 0xFFU));
}

std::vector<std::byte> make_spirv(std::uint32_t version,
                                  const std::vector<std::uint32_t>& capabilities,
                                  const std::vector<std::string>& extensions = {}) {
  std::vector<std::byte> spv;
  append_le32(spv, yacut::effect::kSpirvMagic);
  append_le32(spv, version);
  append_le32(spv, 0U);   // generator
  append_le32(spv, 16U);  // bound
  append_le32(spv, 0U);   // schema

  for (const std::uint32_t cap : capabilities) {
    // OpCapability (opcode 17, 2 words)
    append_le32(spv, (2U << 16U) | 17U);
    append_le32(spv, cap);
  }

  for (const std::string& ext : extensions) {
    // OpExtension (opcode 10): literal null-terminated UTF-8 string padded to 4-byte boundary.
    const std::size_t str_bytes = ext.size() + 1U;
    const std::size_t str_words = (str_bytes + 3U) / 4U;
    const auto total_words = static_cast<std::uint32_t>(1U + str_words);
    append_le32(spv, (total_words << 16U) | 10U);
    for (std::size_t w = 0; w < str_words; ++w) {
      std::uint32_t word = 0U;
      for (std::size_t b = 0; b < 4U; ++b) {
        const std::size_t idx = w * 4U + b;
        const std::uint8_t ch = idx < ext.size() ? static_cast<std::uint8_t>(ext[idx]) : 0U;
        word |= static_cast<std::uint32_t>(ch) << static_cast<unsigned>(b * 8U);
      }
      append_le32(spv, word);
    }
  }

  // OpMemoryModel Logical GLSL450 (opcode 14, 3 words)
  append_le32(spv, (3U << 16U) | 14U);
  append_le32(spv, 0U);
  append_le32(spv, 1U);
  return spv;
}

// ---- 最小无压缩 Store-mode ZIP 构造器（可精确注入任意原始文件名测试路径穿越） --

std::uint32_t crc32_bytes(std::span<const std::byte> data) noexcept {
  std::uint32_t crc = 0xFFFFFFFFU;
  for (const std::byte b : data) {
    crc ^= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(b));
    for (int i = 0; i < 8; ++i) {
      crc = (crc & 1U) ? ((crc >> 1U) ^ 0xEDB88320U) : (crc >> 1U);
    }
  }
  return ~crc;
}

std::vector<std::byte> to_bytes(std::string_view s) {
  std::vector<std::byte> out(s.size());
  if (!s.empty()) {
    std::memcpy(out.data(), s.data(), s.size());
  }
  return out;
}

struct ZipEntryInput {
  std::string name;
  std::vector<std::byte> content;
};

std::vector<std::byte> build_store_zip(const std::vector<ZipEntryInput>& entries) {
  std::vector<std::byte> zip;
  struct CentralMeta {
    std::string name;
    std::uint32_t crc = 0;
    std::uint32_t size = 0;
    std::uint32_t local_offset = 0;
  };
  std::vector<CentralMeta> metas;
  metas.reserve(entries.size());

  for (const auto& e : entries) {
    CentralMeta m;
    m.name = e.name;
    m.crc = crc32_bytes(e.content);
    m.size = static_cast<std::uint32_t>(e.content.size());
    m.local_offset = static_cast<std::uint32_t>(zip.size());
    metas.push_back(m);

    // Local File Header
    append_le32(zip, 0x04034B50U);
    append_le16(zip, 20U);  // version needed
    append_le16(zip, 0U);   // flags
    append_le16(zip, 0U);   // compression = store
    append_le16(zip, 0U);   // mod time
    append_le16(zip, 0U);   // mod date
    append_le32(zip, m.crc);
    append_le32(zip, m.size);
    append_le32(zip, m.size);
    append_le16(zip, static_cast<std::uint16_t>(e.name.size()));
    append_le16(zip, 0U);  // extra len
    for (char ch : e.name) {
      zip.push_back(static_cast<std::byte>(ch));
    }
    zip.insert(zip.end(), e.content.begin(), e.content.end());
  }

  const auto cd_offset = static_cast<std::uint32_t>(zip.size());
  for (const auto& m : metas) {
    // Central Directory Header
    append_le32(zip, 0x02014B50U);
    append_le16(zip, 20U);  // version made by
    append_le16(zip, 20U);  // version needed
    append_le16(zip, 0U);   // flags
    append_le16(zip, 0U);   // compression = store
    append_le16(zip, 0U);   // mod time
    append_le16(zip, 0U);   // mod date
    append_le32(zip, m.crc);
    append_le32(zip, m.size);
    append_le32(zip, m.size);
    append_le16(zip, static_cast<std::uint16_t>(m.name.size()));
    append_le16(zip, 0U);  // extra
    append_le16(zip, 0U);  // comment
    append_le16(zip, 0U);  // disk start
    append_le16(zip, 0U);  // internal attrs
    append_le32(zip, 0U);  // external attrs
    append_le32(zip, m.local_offset);
    for (char ch : m.name) {
      zip.push_back(static_cast<std::byte>(ch));
    }
  }
  const auto cd_size = static_cast<std::uint32_t>(zip.size()) - cd_offset;

  // End of Central Directory Record
  append_le32(zip, 0x06054B50U);
  append_le16(zip, 0U);
  append_le16(zip, 0U);
  append_le16(zip, static_cast<std::uint16_t>(metas.size()));
  append_le16(zip, static_cast<std::uint16_t>(metas.size()));
  append_le32(zip, cd_size);
  append_le32(zip, cd_offset);
  append_le16(zip, 0U);
  return zip;
}

void write_file_bytes(const std::filesystem::path& path, std::span<const std::byte> data) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(ofs.is_open());
  if (!data.empty()) {
    ofs.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
  }
  ASSERT_TRUE(ofs.good());
}

struct ScopedTempDir {
  std::filesystem::path path;

  explicit ScopedTempDir(std::string_view suffix) {
    static std::atomic<std::uint64_t> counter{0};
    const auto id = counter.fetch_add(1U, std::memory_order_relaxed);
    path = std::filesystem::temp_directory_path() /
           ("yacut_effect_pkg_test_" + std::string(suffix) + "_" + std::to_string(id));
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    std::filesystem::create_directories(path, ec);
  }

  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

constexpr std::string_view kSampleManifestJson = R"json({
  "schema_version": 1,
  "id": "com.yacut.transition.test_burn",
  "version": "1.0.0",
  "kind": "transition",
  "entry_shader": {
    "vulkan_spv": "shaders/main.spv",
    "metal_msl": "shaders/main.metal",
    "entry_point": "frag_main"
  },
  "params": [
    { "name": "intensity",  "type": "f64",  "default": 0.8, "min": 0.0, "max": 2.0, "animatable": true },
    { "name": "edge_width", "type": "f64",  "default": 0.08, "min": 0.0, "max": 0.5, "animatable": true },
    { "name": "steps",      "type": "i64",  "default": 4, "animatable": false },
    { "name": "edge_color", "type": "rgba", "default": [1.0, 0.45, 0.1, 1.0], "animatable": true }
  ],
  "textures": [
    { "binding": 1, "name": "u_tex_a", "source": "input_a", "filter": "linear", "address": "clamp" },
    { "binding": 2, "name": "u_tex_b", "source": "input_b", "filter": "linear", "address": "clamp" },
    { "binding": 3, "name": "u_noise", "source": "package_asset", "path": "assets/noise.bin", "color_mode": "data", "filter": "nearest", "address": "repeat" }
  ],
  "uniform_buffer": {
    "binding": 0,
    "size_bytes": 64,
    "fields": [
      { "name": "u_progress",     "type": "f32",  "offset": 0,  "size": 4,  "system": true },
      { "name": "u_duration_sec", "type": "f32",  "offset": 4,  "size": 4,  "system": true },
      { "name": "u_resolution",   "type": "vec2", "offset": 8,  "size": 8,  "system": true },
      { "name": "u_aspect",       "type": "f32",  "offset": 16, "size": 4,  "system": true },
      { "name": "u_intensity",    "type": "f32",  "offset": 20, "size": 4,  "param": "intensity" },
      { "name": "edge_width",     "type": "f32",  "offset": 24, "size": 4 },
      { "name": "u_steps",        "type": "i32",  "offset": 28, "size": 4,  "param": "steps" },
      { "name": "u_edge_color",   "type": "vec4", "offset": 32, "size": 16, "param": "edge_color" }
    ]
  }
})json";

template <typename T>
T read_packed(const std::vector<std::byte>& buf, std::size_t offset) {
  T val{};
  std::memcpy(&val, buf.data() + offset, sizeof(T));
  return val;
}

}  // namespace

TEST(effect_package, Sha256NistTestVectors) {
  // FIPS 180-4 / NIST official SHA-256 vectors.
  EXPECT_EQ(yacut::effect::sha256_hex(""),
            std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
  EXPECT_EQ(yacut::effect::sha256_hex("abc"),
            std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
  EXPECT_EQ(yacut::effect::sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
            std::string("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));

  // Streaming 1,000,000 'a' characters (tests multi-block & chunk boundary buffering).
  Sha256 h;
  const std::string chunk(1000U, 'a');
  for (int i = 0; i < 1000; ++i) {
    h.update(chunk);
  }
  EXPECT_EQ(h.finalize_hex(),
            std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
}

TEST(effect_package, SpirvValidatorWhitelistAndLimits) {
  std::string detail;

  // Valid SPIR-V 1.0 and 1.3 with basic Vulkan 1.1 mobile-safe capabilities.
  const auto spv_10 = make_spirv(0x00010000U, {1U /*Shader*/, 0U /*Matrix*/});
  EXPECT_TRUE(yacut::effect::validate_spirv_binary(spv_10, 64U, 3U, &detail).ok());

  const auto spv_13 =
      make_spirv(0x00010300U, {1U /*Shader*/, 43U /*Sampled1D*/, 44U /*Image1D*/});
  EXPECT_TRUE(yacut::effect::validate_spirv_binary(spv_13, 16384U, 8U, &detail).ok());

  // Bad magic number.
  auto bad_magic = spv_13;
  bad_magic[0] = std::byte{0xFF};
  EXPECT_EQ(yacut::effect::validate_spirv_binary(bad_magic, 64U, 2U, &detail).error(),
            ErrorCode::unsupported_format);

  // Truncated / non-4-byte aligned.
  auto truncated = std::vector<std::byte>(spv_13.begin(), spv_13.begin() + 16);
  EXPECT_EQ(yacut::effect::validate_spirv_binary(truncated).error(),
            ErrorCode::unsupported_format);
  auto unaligned = spv_13;
  unaligned.push_back(std::byte{0});
  EXPECT_EQ(yacut::effect::validate_spirv_binary(unaligned).error(),
            ErrorCode::unsupported_format);

  // SPIR-V 1.4+ rejected.
  const auto spv_14 = make_spirv(0x00010400U, {1U});
  EXPECT_EQ(yacut::effect::validate_spirv_binary(spv_14, 64U, 2U, &detail).error(),
            ErrorCode::unsupported_format);

  // Disallowed capabilities: Float64 (10), Int64 (11), Geometry (2), Tessellation (3),
  // RuntimeDescriptorArray (5302), GroupNonUniform/Subgroup (61).
  for (const std::uint32_t bad_cap : {2U, 3U, 10U, 11U, 61U, 5302U}) {
    const auto spv_bad_cap = make_spirv(0x00010300U, {1U, bad_cap});
    EXPECT_EQ(yacut::effect::validate_spirv_binary(spv_bad_cap, 64U, 2U, &detail).error(),
              ErrorCode::unsupported_format);
  }

  // Unknown OpExtension rejected.
  const auto spv_ext = make_spirv(0x00010300U, {1U}, {"SPV_KHR_shader_draw_parameters"});
  EXPECT_EQ(yacut::effect::validate_spirv_binary(spv_ext, 64U, 2U, &detail).error(),
            ErrorCode::unsupported_format);

  // UBO > 16384 bytes rejected.
  EXPECT_EQ(yacut::effect::validate_spirv_binary(spv_13, 16388U, 2U, &detail).error(),
            ErrorCode::unsupported_format);

  // Textures > 8 rejected.
  EXPECT_EQ(yacut::effect::validate_spirv_binary(spv_13, 64U, 9U, &detail).error(),
            ErrorCode::unsupported_format);
}

TEST(effect_package, ManifestParsingScriptlessScriptReservedAndErrors) {
  // 1. Scriptless manifest.
  std::vector<std::string> warnings;
  const auto parsed = yacut::effect::parse_effect_manifest(kSampleManifestJson, &warnings);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(warnings.empty());

  const EffectManifest& m = parsed.value();
  EXPECT_EQ(m.schema_version, std::uint32_t{1});
  EXPECT_EQ(m.id, std::string("com.yacut.transition.test_burn"));
  EXPECT_EQ(m.kind, EffectKind::transition);
  EXPECT_EQ(m.entry_shader.vulkan_spv, std::string("shaders/main.spv"));
  EXPECT_EQ(m.entry_shader.metal_msl, std::string("shaders/main.metal"));
  EXPECT_EQ(m.entry_shader.entry_point, std::string("frag_main"));
  EXPECT_FALSE(m.script.has_value());
  ASSERT_EQ(m.params.size(), std::size_t{4});
  EXPECT_EQ(m.params[0].type, AnimValueType::f64);
  EXPECT_EQ(m.params[2].type, AnimValueType::i64);
  EXPECT_EQ(m.params[3].type, AnimValueType::color_rgba);
  ASSERT_EQ(m.textures.size(), std::size_t{3});
  EXPECT_EQ(m.textures[2].source, TextureSource::package_asset);
  EXPECT_EQ(m.textures[2].color_mode, TextureColorMode::data);
  EXPECT_EQ(m.textures[2].filter, SamplerFilter::nearest);
  EXPECT_EQ(m.textures[2].address, SamplerAddress::repeat);
  EXPECT_EQ(m.uniform_buffer.size_bytes, std::uint32_t{64});
  ASSERT_EQ(m.uniform_buffer.fields.size(), std::size_t{8});
  EXPECT_EQ(m.uniform_buffer.fields[5].effective_param_name(), std::string_view("edge_width"));
  EXPECT_EQ(m.uniform_buffer.fields[4].effective_param_name(), std::string_view("intensity"));

  // 2. Script-reserved + Phase 5 multi-shader manifest.
  constexpr std::string_view kScriptAndMultiPassJson = R"json({
    "schema_version": 1,
    "id": "com.yacut.filter.glow_multipass",
    "version": "1.2.0",
    "kind": "filter",
    "shaders": {
      "blur_h": { "vulkan_spv": "shaders/blur_h.spv", "metal_msl": "shaders/blur_h.metal" },
      "combine": { "vulkan_spv": "shaders/combine.spv", "metal_msl": "shaders/combine.metal" }
    },
    "script": {
      "engine": "lua54",
      "entry": "scripts/eval.lua",
      "function": "eval"
    },
    "textures": [
      { "binding": 1, "name": "u_prev", "source": "prev_pass", "color_mode": "working_color" }
    ],
    "uniform_buffer": {
      "binding": 0,
      "size_bytes": 16,
      "fields": [
        { "name": "u_progress", "type": "f32", "offset": 0, "size": 4, "system": true }
      ]
    }
  })json";

  warnings.clear();
  const auto mp = yacut::effect::parse_effect_manifest(kScriptAndMultiPassJson, &warnings);
  ASSERT_TRUE(mp.has_value());
  EXPECT_TRUE(warnings.empty());
  EXPECT_EQ(mp.value().kind, EffectKind::filter);
  ASSERT_TRUE(mp.value().script.has_value());
  EXPECT_EQ(mp.value().script->engine, std::string("lua54"));
  EXPECT_EQ(mp.value().script->entry, std::string("scripts/eval.lua"));
  EXPECT_EQ(mp.value().script->function, std::string("eval"));
  EXPECT_EQ(mp.value().shaders.size(), std::size_t{2});
  ASSERT_EQ(mp.value().textures.size(), std::size_t{1});
  EXPECT_EQ(mp.value().textures[0].source, TextureSource::prev_pass);
  EXPECT_EQ(mp.value().textures[0].color_mode, TextureColorMode::working_color);

  // 3. Error cases.
  EXPECT_EQ(yacut::effect::parse_effect_manifest("{not json").error(), ErrorCode::invalid_argument);
  EXPECT_EQ(yacut::effect::parse_effect_manifest(
                R"({"schema_version": 2, "id": "x", "kind": "transition", "entry_shader": {"metal_msl": "a.metal"}})")
                .error(),
            ErrorCode::unsupported_format);
  // UBO field overflowing size_bytes
  EXPECT_EQ(yacut::effect::parse_effect_manifest(R"({
    "schema_version": 1, "id": "x", "kind": "transition",
    "entry_shader": {"metal_msl": "shaders/a.metal"},
    "uniform_buffer": {"binding": 0, "size_bytes": 8, "fields": [
      {"name": "u_c", "type": "vec4", "offset": 0, "size": 16}
    ]}
  })")
                .error(),
            ErrorCode::invalid_argument);
  // Path traversal in manifest package_asset
  EXPECT_EQ(yacut::effect::parse_effect_manifest(R"({
    "schema_version": 1, "id": "x", "kind": "transition",
    "entry_shader": {"metal_msl": "shaders/a.metal"},
    "textures": [{"binding": 1, "name": "t", "source": "package_asset", "path": "../secret.png"}]
  })")
                .error(),
            ErrorCode::invalid_argument);
  // UBO > 16 KB
  EXPECT_EQ(yacut::effect::parse_effect_manifest(R"({
    "schema_version": 1, "id": "x", "kind": "transition",
    "entry_shader": {"metal_msl": "shaders/a.metal"},
    "uniform_buffer": {"binding": 0, "size_bytes": 16400, "fields": []}
  })")
                .error(),
            ErrorCode::unsupported_format);
}

TEST(effect_package, LoadZipAndUnpackedDirectoryDeduplicationAndSamplePackage) {
  ScopedTempDir tmp("zip_vs_dir");
  const auto spv_bytes = make_spirv(0x00010300U, {1U});
  const auto msl_bytes = to_bytes("fragment float4 frag_main() { return float4(1.0); }");
  const auto noise_bytes = to_bytes("\x89PNG\r\n\x1a\nFAKE_NOISE_DATA_0123456789");
  const auto manifest_bytes = to_bytes(kSampleManifestJson);

  // 1. Write unpacked directory package.
  const std::filesystem::path dir_pkg_path = tmp.path / "unpacked_burn";
  write_file_bytes(dir_pkg_path / "manifest.json", manifest_bytes);
  write_file_bytes(dir_pkg_path / "shaders/main.spv", spv_bytes);
  write_file_bytes(dir_pkg_path / "shaders/main.metal", msl_bytes);
  write_file_bytes(dir_pkg_path / "assets/noise.bin", noise_bytes);

  // 2. Write matching .yafx ZIP archive.
  const auto zip_bytes = build_store_zip({
      {"manifest.json", manifest_bytes},
      {"shaders/main.spv", spv_bytes},
      {"shaders/main.metal", msl_bytes},
      {"assets/noise.bin", noise_bytes},
  });
  const std::filesystem::path zip_pkg_path = tmp.path / "test_burn.yafx";
  write_file_bytes(zip_pkg_path, zip_bytes);

  EffectPackageRegistry registry;
  const auto from_dir = registry.load_from_path(dir_pkg_path);
  ASSERT_TRUE(from_dir.has_value());
  const auto from_zip = registry.load_from_path(zip_pkg_path);
  ASSERT_TRUE(from_zip.has_value());

  // Identical content from dir and ZIP deduplicates to the exact same immutable snapshot!
  EXPECT_EQ(from_dir.value()->sha256.size(), std::size_t{64});
  EXPECT_EQ(from_dir.value()->sha256, from_zip.value()->sha256);
  EXPECT_EQ(from_dir.value().get(), from_zip.value().get());
  EXPECT_EQ(registry.cached_package_count(), std::size_t{1});
  EXPECT_EQ(from_zip.value()->entry_shader.vulkan_spv, spv_bytes);
  EXPECT_EQ(from_zip.value()->assets.at("assets/noise.bin"), noise_bytes);

  // 3. Verify real generated sample package tests/data/packages/burn_wipe.yafx when present.
  const std::filesystem::path sample_yafx =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests/data/packages/burn_wipe.yafx";
  if (std::filesystem::exists(sample_yafx)) {
    const auto burn_pkg = registry.load_from_path(sample_yafx);
    ASSERT_TRUE(burn_pkg.has_value());
    const EffectPackage& pkg = *burn_pkg.value();
    EXPECT_EQ(pkg.manifest.id, std::string("com.yacut.transition.burn_wipe"));
    EXPECT_EQ(pkg.manifest.kind, EffectKind::transition);
    EXPECT_EQ(pkg.entry_shader.entry_point, std::string("frag_main"));
    EXPECT_FALSE(pkg.entry_shader.vulkan_spv.empty());
    EXPECT_FALSE(pkg.entry_shader.metal_msl.empty());
    EXPECT_TRUE(pkg.assets.contains("assets/noise_mask.png"));
    EXPECT_FALSE(pkg.assets.at("assets/noise_mask.png").empty());
    EXPECT_EQ(pkg.manifest.uniform_buffer.size_bytes, std::uint32_t{48});

    // Run DirectUniformEvaluator on real burn_wipe.yafx and check std140 offsets.
    DirectUniformEvaluator evaluator;
    const SystemUniforms sys{.progress = 0.5F, .duration_sec = 1.2F, .width = 1920.0F, .height = 1080.0F};
    const EvaluatedArgs args{
        NamedEvaluatedArg{"intensity", 1.5},
        NamedEvaluatedArg{"edge_width", 0.12},
        NamedEvaluatedArg{"edge_color", ColorRGBA{1.0F, 0.5F, 0.25F, 0.9F}},
    };
    const auto plan = evaluator.evaluate(pkg, sys, args, /*working_color_is_linear=*/true);
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan.value().warnings.empty());
    ASSERT_EQ(plan.value().passes.size(), std::size_t{1});
    const auto& ubo = plan.value().passes[0].uniform_bytes;
    ASSERT_EQ(ubo.size(), std::size_t{48});
    EXPECT_NEAR(read_packed<float>(ubo, 0), 0.5F, 1e-6F);
    EXPECT_NEAR(read_packed<float>(ubo, 4), 1.2F, 1e-6F);
    EXPECT_NEAR(read_packed<float>(ubo, 8), 1920.0F, 1e-6F);
    EXPECT_NEAR(read_packed<float>(ubo, 12), 1080.0F, 1e-6F);
    EXPECT_NEAR(read_packed<float>(ubo, 16), 1.5F, 1e-6F);
    EXPECT_NEAR(read_packed<float>(ubo, 20), 0.12F, 1e-6F);
    // Padding bytes 24..31 must stay zero.
    EXPECT_EQ(read_packed<std::uint64_t>(ubo, 24), std::uint64_t{0});
    // Linearized edge_color RGB + unchanged Alpha at offset 32.
    EXPECT_NEAR(read_packed<float>(ubo, 32), yacut::core::color_math::srgb_to_linear(1.0F), 1e-6F);
    EXPECT_NEAR(read_packed<float>(ubo, 36), yacut::core::color_math::srgb_to_linear(0.5F), 1e-6F);
    EXPECT_NEAR(read_packed<float>(ubo, 40), yacut::core::color_math::srgb_to_linear(0.25F), 1e-6F);
    EXPECT_NEAR(read_packed<float>(ubo, 44), 0.9F, 1e-6F);
  }
}

TEST(effect_package, PathTraversalRejectionInvalidSpirvInZipAndRegistryConcurrency) {
  const auto spv_ok = make_spirv(0x00010300U, {1U});
  const auto spv_float64 = make_spirv(0x00010300U, {1U, 10U /*Float64*/});
  const auto msl = to_bytes("fragment float4 frag_main() { return float4(0.0); }");
  const auto noise = to_bytes("noise");
  const auto manifest = to_bytes(kSampleManifestJson);

  EffectPackageRegistry registry;

  // 1. Path traversal / absolute paths inside ZIP must be rejected.
  for (const char* bad_entry :
       {"../evil.txt", "/etc/passwd", "shaders/../../escape.spv", "assets\\backslash.png"}) {
    const auto bad_zip = build_store_zip({
        {"manifest.json", manifest},
        {"shaders/main.spv", spv_ok},
        {"shaders/main.metal", msl},
        {"assets/noise.bin", noise},
        {bad_entry, to_bytes("pwned")},
    });
    const auto res = registry.load_from_zip_bytes(bad_zip);
    EXPECT_FALSE(res.has_value());
    EXPECT_EQ(res.error(), ErrorCode::invalid_argument);
  }

  // 2. ZIP containing disallowed SPIR-V capability (Float64) must be rejected.
  const auto bad_spv_zip = build_store_zip({
      {"manifest.json", manifest},
      {"shaders/main.spv", spv_float64},
      {"shaders/main.metal", msl},
      {"assets/noise.bin", noise},
  });
  const auto bad_spv_res = registry.load_from_zip_bytes(bad_spv_zip);
  EXPECT_FALSE(bad_spv_res.has_value());
  EXPECT_EQ(bad_spv_res.error(), ErrorCode::unsupported_format);

  // 3. Logical ID register / find / unregister.
  ScopedTempDir tmp("registry_conc");
  const auto good_zip = build_store_zip({
      {"manifest.json", manifest},
      {"shaders/main.spv", spv_ok},
      {"shaders/main.metal", msl},
      {"assets/noise.bin", noise},
  });
  const std::filesystem::path zip_path = tmp.path / "valid.yafx";
  write_file_bytes(zip_path, good_zip);

  ASSERT_TRUE(registry.register_package("logical.burn", zip_path).ok());
  EXPECT_EQ(registry.registered_id_count(), std::size_t{1});
  const auto found = registry.find_by_id("logical.burn");
  ASSERT_TRUE(found != nullptr);
  EXPECT_EQ(registry.find_by_sha256(found->sha256).get(), found.get());
  EXPECT_TRUE(registry.unregister_package("logical.burn"));
  EXPECT_FALSE(registry.unregister_package("logical.burn"));
  EXPECT_TRUE(registry.find_by_id("logical.burn") == nullptr);

  // 4. Multi-threaded concurrent access (load_from_path, load_from_zip_bytes, register/find/unregister).
  std::atomic<int> error_count{0};
  const std::string expected_sha = found->sha256;
  constexpr int kThreads = 8;
  constexpr int kIters = 50;
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t]() {
      const std::string my_id = "worker.pkg." + std::to_string(t);
      for (int i = 0; i < kIters; ++i) {
        auto a = registry.load_from_path(zip_path);
        auto b = registry.load_from_zip_bytes(good_zip);
        if (!a || !b || a.value()->sha256 != expected_sha || a.value().get() != b.value().get()) {
          error_count.fetch_add(1, std::memory_order_relaxed);
        }
        if (!registry.register_package(my_id, zip_path).ok()) {
          error_count.fetch_add(1, std::memory_order_relaxed);
        }
        auto looked = registry.find_by_id(my_id);
        if (!looked || looked->sha256 != expected_sha) {
          error_count.fetch_add(1, std::memory_order_relaxed);
        }
        registry.unregister_package(my_id);
      }
    });
  }
  for (auto& w : workers) {
    w.join();
  }
  EXPECT_EQ(error_count.load(), 0);
  EXPECT_EQ(registry.cached_package_count(), std::size_t{1});
}

TEST(effect_package, DirectUniformEvaluatorStd140AndColorLinearization) {
  const auto parsed = yacut::effect::parse_effect_manifest(kSampleManifestJson);
  ASSERT_TRUE(parsed.has_value());

  EffectPackage pkg;
  pkg.manifest = parsed.value();

  DirectUniformEvaluator evaluator;
  const SystemUniforms sys{
      .progress = 0.25F,
      .duration_sec = 2.0F,
      .width = 1280.0F,
      .height = 720.0F,
  };

  // Case A: linear working color space + type mismatch fallback on `steps` + omitted `edge_width`.
  const EvaluatedArgs args_a{
      NamedEvaluatedArg{"intensity", 1.25},
      NamedEvaluatedArg{"steps", std::string("not_an_int")},  // type mismatch -> fallback to 4 + warning
      NamedEvaluatedArg{"edge_color", ColorRGBA{0.5F, 0.25F, 0.8F, 0.6F}},
  };
  const auto plan_lin = evaluator.evaluate(pkg, sys, args_a, /*working_color_is_linear=*/true);
  ASSERT_TRUE(plan_lin.has_value());
  ASSERT_EQ(plan_lin.value().warnings.size(), std::size_t{1});  // type mismatch warning
  ASSERT_EQ(plan_lin.value().passes.size(), std::size_t{1});

  const auto& ubo_lin = plan_lin.value().passes[0].uniform_bytes;
  ASSERT_EQ(ubo_lin.size(), std::size_t{64});
  EXPECT_NEAR(read_packed<float>(ubo_lin, 0), 0.25F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo_lin, 4), 2.0F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo_lin, 8), 1280.0F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo_lin, 12), 720.0F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo_lin, 16), 1280.0F / 720.0F, 1e-5F);
  EXPECT_NEAR(read_packed<float>(ubo_lin, 20), 1.25F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo_lin, 24), 0.08F, 1e-6F);  // manifest default
  EXPECT_EQ(read_packed<std::int32_t>(ubo_lin, 28), std::int32_t{4});  // fallback to manifest default

  // ColorRGBA RGB linearized via srgb_to_linear, Alpha stays linear 0.6F.
  EXPECT_NEAR(read_packed<float>(ubo_lin, 32), yacut::core::color_math::srgb_to_linear(0.5F), 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo_lin, 36), yacut::core::color_math::srgb_to_linear(0.25F), 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo_lin, 40), yacut::core::color_math::srgb_to_linear(0.8F), 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo_lin, 44), 0.6F, 1e-6F);

  // Case B: non-linear SDR working color space -> ColorRGBA RGB passed verbatim without srgb_to_linear.
  const EvaluatedArgs args_b{
      NamedEvaluatedArg{"intensity", 0.5},
      NamedEvaluatedArg{"edge_width", 0.1},
      NamedEvaluatedArg{"steps", std::int64_t{7}},
      NamedEvaluatedArg{"edge_color", ColorRGBA{0.5F, 0.25F, 0.8F, 0.6F}},
  };
  const auto plan_srgb = evaluator.evaluate(pkg, sys, args_b, /*working_color_is_linear=*/false);
  ASSERT_TRUE(plan_srgb.has_value());
  EXPECT_TRUE(plan_srgb.value().warnings.empty());
  const auto& ubo_srgb = plan_srgb.value().passes[0].uniform_bytes;
  EXPECT_EQ(read_packed<std::int32_t>(ubo_srgb, 28), std::int32_t{7});
  EXPECT_NEAR(read_packed<float>(ubo_srgb, 32), 0.5F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo_srgb, 36), 0.25F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo_srgb, 40), 0.8F, 1e-6F);
  EXPECT_NEAR(read_packed<float>(ubo_srgb, 44), 0.6F, 1e-6F);

  // Case C: script-reserved package emits warning and falls back to direct packing.
  pkg.manifest.script = yacut::effect::EffectScriptDecl{
      .engine = "lua54", .entry = "scripts/eval.lua", .function = "eval"};
  const auto plan_script = evaluator.evaluate(pkg, sys, args_b, /*working_color_is_linear=*/false);
  ASSERT_TRUE(plan_script.has_value());
  EXPECT_FALSE(plan_script.value().warnings.empty());
  EXPECT_EQ(plan_script.value().passes.size(), std::size_t{1});
}

TEST(effect_package, AuditRegressionEdgeCases) {
  // 1. Empty Sha256::update(span<const uint8_t>{}) after partial update (no nullptr memcpy UB).
  {
    Sha256 h;
    h.update("ab");
    h.update(std::span<const std::uint8_t>{});
    h.update("c");
    EXPECT_EQ(h.finalize_hex(),
              std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
  }

  // 2. uint64 > INT64_MAX default rejected for i64, preserved losslessly for bignumber.
  {
    EXPECT_EQ(yacut::effect::parse_effect_manifest(R"({
      "schema_version": 1, "id": "x", "kind": "transition",
      "entry_shader": {"metal_msl": "shaders/a.metal"},
      "params": [{"name": "huge", "type": "i64", "default": 9223372036854775808}]
    })")
                  .error(),
              ErrorCode::invalid_argument);

    const auto bn = yacut::effect::parse_effect_manifest(R"({
      "schema_version": 1, "id": "x", "kind": "transition",
      "entry_shader": {"metal_msl": "shaders/a.metal"},
      "params": [{"name": "huge", "type": "bignumber", "default": 9223372036854775808}]
    })");
    ASSERT_TRUE(bn.has_value());
    EXPECT_EQ(std::get<yacut::core::BigNumber>(bn.value().params[0].default_value).to_string(),
              std::string("9223372036854775808"));
  }

  // 3. Duplicate UBO field names, overlapping [offset, offset+size), texture binding 0, and
  // aligned UniformFieldType (bool/uvec/mat2/mat3).
  {
    EXPECT_EQ(yacut::effect::parse_effect_manifest(R"({
      "schema_version": 1, "id": "x", "kind": "transition",
      "entry_shader": {"metal_msl": "shaders/a.metal"},
      "uniform_buffer": {"binding": 0, "size_bytes": 16, "fields": [
        {"name": "u_a", "type": "f32", "offset": 0, "size": 4},
        {"name": "u_a", "type": "f32", "offset": 4, "size": 4}
      ]}
    })")
                  .error(),
              ErrorCode::invalid_argument);

    EXPECT_EQ(yacut::effect::parse_effect_manifest(R"({
      "schema_version": 1, "id": "x", "kind": "transition",
      "entry_shader": {"metal_msl": "shaders/a.metal"},
      "uniform_buffer": {"binding": 0, "size_bytes": 16, "fields": [
        {"name": "u_a", "type": "vec2", "offset": 0, "size": 8},
        {"name": "u_b", "type": "f32", "offset": 4, "size": 4}
      ]}
    })")
                  .error(),
              ErrorCode::invalid_argument);

    EXPECT_EQ(yacut::effect::parse_effect_manifest(R"({
      "schema_version": 1, "id": "x", "kind": "transition",
      "entry_shader": {"metal_msl": "shaders/a.metal"},
      "textures": [{"binding": 0, "name": "u_tex_a", "source": "input_a"}]
    })")
                  .error(),
              ErrorCode::invalid_argument);

    const auto aligned_types = yacut::effect::parse_effect_manifest(R"({
      "schema_version": 1, "id": "x", "kind": "transition",
      "entry_shader": {"metal_msl": "shaders/a.metal"},
      "params": [{"name": "flag", "type": "bool", "default": true}],
      "uniform_buffer": {"binding": 0, "size_bytes": 96, "fields": [
        {"name": "u_flag", "type": "bool", "offset": 0, "size": 4, "param": "flag"},
        {"name": "u_uv2", "type": "uvec2", "offset": 8, "size": 8},
        {"name": "u_m2", "type": "mat2", "offset": 16, "size": 32},
        {"name": "u_m3", "type": "mat3", "offset": 48, "size": 48}
      ]}
    })");
    ASSERT_TRUE(aligned_types.has_value());
    EXPECT_EQ(aligned_types.value().uniform_buffer.fields[0].type, UniformFieldType::boolean);
    EXPECT_EQ(aligned_types.value().uniform_buffer.fields[1].type, UniformFieldType::uvec2);
    EXPECT_EQ(aligned_types.value().uniform_buffer.fields[2].type, UniformFieldType::mat2);
    EXPECT_EQ(aligned_types.value().uniform_buffer.fields[3].type, UniformFieldType::mat3);

    EffectPackage bool_pkg;
    bool_pkg.manifest = aligned_types.value();
    DirectUniformEvaluator evaluator;
    const auto plan = evaluator.evaluate(
        bool_pkg, SystemUniforms{}, {NamedEvaluatedArg{"flag", true}}, false);
    ASSERT_TRUE(plan.has_value());
    EXPECT_EQ(read_packed<std::uint32_t>(plan.value().passes[0].uniform_bytes, 0), std::uint32_t{1});
  }

  // 4. ZIP duplicate entry rejection, max-entries rejection, and 0-byte asset handling.
  {
    const auto spv_ok = make_spirv(0x00010300U, {1U});
    const auto msl = to_bytes("fragment float4 frag_main() { return float4(0.0); }");
    const auto manifest = to_bytes(kSampleManifestJson);

    // Duplicate manifest.json rejected.
    const auto dup_zip = build_store_zip({
        {"manifest.json", manifest},
        {"manifest.json", manifest},
        {"shaders/main.spv", spv_ok},
        {"shaders/main.metal", msl},
        {"assets/noise.bin", to_bytes("x")},
    });
    EXPECT_EQ(yacut::effect::load_effect_package_from_zip_bytes(dup_zip).error(),
              ErrorCode::invalid_argument);

    // > kMaxZipEntries rejected.
    std::vector<ZipEntryInput> many_entries;
    many_entries.reserve(yacut::effect::kMaxZipEntries + 1U);
    for (std::uint32_t i = 0; i <= yacut::effect::kMaxZipEntries; ++i) {
      many_entries.push_back({"f_" + std::to_string(i) + ".bin", {}});
    }
    const auto huge_zip = build_store_zip(many_entries);
    EXPECT_EQ(yacut::effect::load_effect_package_from_zip_bytes(huge_zip).error(),
              ErrorCode::invalid_argument);

    // 0-byte package_asset loads cleanly without malloc(0) failure.
    const auto empty_asset_zip = build_store_zip({
        {"manifest.json", manifest},
        {"shaders/main.spv", spv_ok},
        {"shaders/main.metal", msl},
        {"assets/noise.bin", {}},
    });
    const auto zero_ok = yacut::effect::load_effect_package_from_zip_bytes(empty_asset_zip);
    ASSERT_TRUE(zero_ok.has_value());
    EXPECT_TRUE(zero_ok.value().assets.at("assets/noise.bin").empty());
  }

  // 5. DirectoryFileReader symlink-escape rejection & registry reload_from_path / re-registration.
  {
    ScopedTempDir tmp("symlink_and_reload");
    const auto spv_ok = make_spirv(0x00010300U, {1U});
    const auto msl = to_bytes("fragment float4 frag_main() { return float4(1.0); }");
    const auto manifest = to_bytes(kSampleManifestJson);

    const std::filesystem::path outside_secret = tmp.path / "outside_secret.bin";
    write_file_bytes(outside_secret, to_bytes("SECRET"));

    const std::filesystem::path pkg_dir = tmp.path / "pkg";
    write_file_bytes(pkg_dir / "manifest.json", manifest);
    write_file_bytes(pkg_dir / "shaders/main.spv", spv_ok);
    write_file_bytes(pkg_dir / "shaders/main.metal", msl);
    std::filesystem::create_directories(pkg_dir / "assets");

    std::error_code ec;
    std::filesystem::create_symlink(outside_secret, pkg_dir / "assets/noise.bin", ec);
    if (!ec) {
      const auto escaped = yacut::effect::load_effect_package_from_directory(pkg_dir);
      EXPECT_FALSE(escaped.has_value());
      EXPECT_EQ(escaped.error(), ErrorCode::invalid_argument);
      std::filesystem::remove(pkg_dir / "assets/noise.bin", ec);
    }

    // Replace with real file, register, then modify on disk and re-register -> fresh sha256!
    write_file_bytes(pkg_dir / "assets/noise.bin", to_bytes("v1"));
    EffectPackageRegistry registry;
    ASSERT_TRUE(registry.register_package("dev.pkg", pkg_dir).ok());
    const auto v1 = registry.find_by_id("dev.pkg");
    ASSERT_TRUE(v1 != nullptr);

    write_file_bytes(pkg_dir / "assets/noise.bin", to_bytes("v2_updated"));
    ASSERT_TRUE(registry.register_package("dev.pkg", pkg_dir).ok());
    const auto v2 = registry.find_by_id("dev.pkg");
    ASSERT_TRUE(v2 != nullptr);
    EXPECT_NE(v1->sha256, v2->sha256);
    EXPECT_EQ(v2->assets.at("assets/noise.bin"), to_bytes("v2_updated"));
  }
}

TEST(effect_package, MultiShaderPerPassLayoutFallbackAndPackageLoadValidation) {
  constexpr std::string_view kMultiShaderManifest = R"json({
    "schema_version": 1,
    "id": "com.yacut.transition.multi_shader_layout_test",
    "version": "1.0.0",
    "kind": "transition",
    "entry_shader": {
      "vulkan_spv": "shaders/combine.spv",
      "metal_msl": "shaders/combine.metal",
      "entry_point": "frag_main"
    },
    "shaders": {
      "extract": {
        "vulkan_spv": "shaders/extract.spv",
        "metal_msl": "shaders/extract.metal",
        "entry_point": "frag_main",
        "textures": [
          { "binding": 1, "name": "u_tex_a", "source": "input_a" },
          { "binding": 2, "name": "u_noise", "source": "package_asset", "path": "assets/shader_only_noise.png", "color_mode": "data", "address": "repeat" }
        ],
        "uniform_buffer": {
          "binding": 0,
          "size_bytes": 32,
          "fields": [
            { "name": "u_progress",   "type": "f32",  "offset": 0, "size": 4, "system": true },
            { "name": "u_resolution", "type": "vec2", "offset": 8, "size": 8, "system": true },
            { "name": "u_gain",       "type": "f32",  "offset": 16, "size": 4 }
          ]
        }
      },
      "fallback_pass": {
        "vulkan_spv": "shaders/fallback.spv",
        "metal_msl": "shaders/fallback.metal"
      },
      "combine": {
        "vulkan_spv": "shaders/combine.spv",
        "metal_msl": "shaders/combine.metal",
        "textures": [
          { "binding": 1, "name": "u_tex_a", "source": "input_a" },
          { "binding": 2, "name": "u_tex_b", "source": "input_b" },
          { "binding": 3, "name": "u_glow",  "source": "prev_pass" }
        ],
        "uniform_buffer": {
          "binding": 0,
          "size_bytes": 16,
          "fields": [
            { "name": "u_progress", "type": "f32", "offset": 0, "size": 4, "system": true }
          ]
        }
      }
    },
    "textures": [
      { "binding": 1, "name": "u_top_a", "source": "input_a" }
    ],
    "uniform_buffer": {
      "binding": 0,
      "size_bytes": 48,
      "fields": [
        { "name": "u_progress", "type": "f32", "offset": 0, "size": 4, "system": true }
      ]
    }
  })json";

  const auto spv_ok = make_spirv(0x00010300U, {1U});
  const auto spv_bad_cap = make_spirv(0x00010300U, {1U, 10U /*Float64*/});
  const auto msl = to_bytes("fragment float4 frag_main() { return float4(1.0); }");
  const auto noise = to_bytes("SHADER_ONLY_NOISE");

  // 1. Valid multi-shader package: per-shader UBO/textures override top-level, omitted shader falls back,
  //    and assets declared only in shaders[name].textures[] are loaded & included in sha256.
  const auto valid_zip = build_store_zip({
      {"manifest.json", to_bytes(kMultiShaderManifest)},
      {"shaders/extract.spv", spv_ok},
      {"shaders/extract.metal", msl},
      {"shaders/fallback.spv", spv_ok},
      {"shaders/fallback.metal", msl},
      {"shaders/combine.spv", spv_ok},
      {"shaders/combine.metal", msl},
      {"assets/shader_only_noise.png", noise},
  });
  const auto loaded = yacut::effect::load_effect_package_from_zip_bytes(valid_zip);
  ASSERT_TRUE(loaded.has_value());
  const EffectPackage& pkg = loaded.value();
  EXPECT_EQ(pkg.shaders.size(), std::size_t{3});
  EXPECT_EQ(pkg.manifest.shader_uniform_buffer("extract").size_bytes, std::uint32_t{32});
  EXPECT_EQ(pkg.manifest.shader_textures("extract").size(), std::size_t{2});
  EXPECT_EQ(pkg.manifest.shader_uniform_buffer("combine").size_bytes, std::uint32_t{16});
  EXPECT_EQ(pkg.manifest.shader_textures("combine").size(), std::size_t{3});
  // Omitted per-shader UBO/textures fall back to top-level manifest values.
  EXPECT_EQ(pkg.manifest.shader_uniform_buffer("fallback_pass").size_bytes, std::uint32_t{48});
  ASSERT_EQ(pkg.manifest.shader_textures("fallback_pass").size(), std::size_t{1});
  EXPECT_EQ(pkg.manifest.shader_textures("fallback_pass")[0].name, std::string("u_top_a"));
  ASSERT_TRUE(pkg.assets.contains("assets/shader_only_noise.png"));
  EXPECT_EQ(pkg.assets.at("assets/shader_only_noise.png"), noise);

  // 2. Invalid SPIR-V in a named shader MUST fail package load.
  const auto bad_named_spv_zip = build_store_zip({
      {"manifest.json", to_bytes(kMultiShaderManifest)},
      {"shaders/extract.spv", spv_bad_cap},
      {"shaders/extract.metal", msl},
      {"shaders/fallback.spv", spv_ok},
      {"shaders/fallback.metal", msl},
      {"shaders/combine.spv", spv_ok},
      {"shaders/combine.metal", msl},
      {"assets/shader_only_noise.png", noise},
  });
  EXPECT_EQ(yacut::effect::load_effect_package_from_zip_bytes(bad_named_spv_zip).error(),
            ErrorCode::unsupported_format);

  // 3. Per-shader UBO > 16KB and per-shader textures > 8 rejected at manifest parse.
  EXPECT_EQ(yacut::effect::parse_effect_manifest(R"({
    "schema_version": 1, "id": "x", "kind": "transition",
    "shaders": {
      "huge_ubo": {
        "metal_msl": "shaders/a.metal",
        "uniform_buffer": { "binding": 0, "size_bytes": 16400, "fields": [] }
      }
    }
  })")
                .error(),
            ErrorCode::unsupported_format);

  EXPECT_EQ(yacut::effect::parse_effect_manifest(R"({
    "schema_version": 1, "id": "x", "kind": "transition",
    "shaders": {
      "too_many_tex": {
        "metal_msl": "shaders/a.metal",
        "textures": [
          {"binding": 1, "name": "t1", "source": "input_a"},
          {"binding": 2, "name": "t2", "source": "input_a"},
          {"binding": 3, "name": "t3", "source": "input_a"},
          {"binding": 4, "name": "t4", "source": "input_a"},
          {"binding": 5, "name": "t5", "source": "input_a"},
          {"binding": 6, "name": "t6", "source": "input_a"},
          {"binding": 7, "name": "t7", "source": "input_a"},
          {"binding": 8, "name": "t8", "source": "input_a"},
          {"binding": 9, "name": "t9", "source": "input_a"}
        ]
      }
    }
  })")
                .error(),
            ErrorCode::unsupported_format);
}

TEST(effect_package, ManifestBoundsPaddingParsingAndValidation) {
  // 1) 缺省 bounds_padding 默认全 0。
  const auto def_parsed = yacut::effect::parse_effect_manifest(kSampleManifestJson);
  ASSERT_TRUE(def_parsed.has_value());
  EXPECT_TRUE(def_parsed.value().bounds_padding.is_zero());

  // 2) 合法边界值 [0.0, 2048.0] 精确解析（含部分字段省略）。
  const auto valid_bp = yacut::effect::parse_effect_manifest(R"({
    "schema_version": 1,
    "id": "com.yacut.filter.glow",
    "kind": "filter",
    "bounds_padding": { "top": 12.5, "right": 24, "bottom": 0, "left": 2048.0 },
    "entry_shader": { "metal_msl": "shaders/glow.metal" }
  })");
  ASSERT_TRUE(valid_bp.has_value());
  EXPECT_FALSE(valid_bp.value().bounds_padding.is_zero());
  EXPECT_NEAR(valid_bp.value().bounds_padding.top, 12.5, 1e-9);
  EXPECT_NEAR(valid_bp.value().bounds_padding.right, 24.0, 1e-9);
  EXPECT_NEAR(valid_bp.value().bounds_padding.bottom, 0.0, 1e-9);
  EXPECT_NEAR(valid_bp.value().bounds_padding.left, 2048.0, 1e-9);

  // 3) 非法值：负数、超出 2048、非对象、非数字均返回 invalid_argument。
  EXPECT_EQ(yacut::effect::parse_effect_manifest(R"({
    "schema_version": 1, "id": "x", "kind": "filter",
    "bounds_padding": { "top": -1.0 },
    "entry_shader": { "metal_msl": "shaders/a.metal" }
  })")
                .error(),
            ErrorCode::invalid_argument);
  EXPECT_EQ(yacut::effect::parse_effect_manifest(R"({
    "schema_version": 1, "id": "x", "kind": "filter",
    "bounds_padding": { "right": 2048.5 },
    "entry_shader": { "metal_msl": "shaders/a.metal" }
  })")
                .error(),
            ErrorCode::invalid_argument);
  EXPECT_EQ(yacut::effect::parse_effect_manifest(R"({
    "schema_version": 1, "id": "x", "kind": "filter",
    "bounds_padding": 16,
    "entry_shader": { "metal_msl": "shaders/a.metal" }
  })")
                .error(),
            ErrorCode::invalid_argument);
  EXPECT_EQ(yacut::effect::parse_effect_manifest(R"({
    "schema_version": 1, "id": "x", "kind": "filter",
    "bounds_padding": { "left": "bad" },
    "entry_shader": { "metal_msl": "shaders/a.metal" }
  })")
                .error(),
            ErrorCode::invalid_argument);
}

TEST(effect_package, ManifestSemanticMetadataAndFastManifestOnlyLoader) {
  // 1. Transition without explicit layout defaults to "handle".
  const auto def_tr = yacut::effect::parse_effect_manifest(kSampleManifestJson);
  ASSERT_TRUE(def_tr.has_value());
  EXPECT_EQ(def_tr.value().layout, std::string("handle"));
  EXPECT_FALSE(def_tr.value().default_duration_ms.has_value());

  // 2. Full semantic metadata parses and roundtrips cleanly.
  constexpr std::string_view kMetaJson = R"json({
    "schema_version": 1,
    "id": "com.yacut.builtin.sample_wipe",
    "version": "1.0.0",
    "kind": "transition",
    "display_name": "Sample Wipe",
    "description": "Directional wipe transition.",
    "tags": ["wipe", "directional"],
    "layout": "ripple",
    "default_duration_ms": 500,
    "entry_shader": { "glsl": "shaders/main.frag" },
    "params": [
      { "name": "angle", "type": "f64", "default": 0.0, "min": 0.0, "max": 360.0, "description": "Wipe angle in degrees." }
    ]
  })json";

  const auto parsed = yacut::effect::parse_effect_manifest(kMetaJson);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed.value().display_name, std::string("Sample Wipe"));
  EXPECT_EQ(parsed.value().description, std::string("Directional wipe transition."));
  ASSERT_EQ(parsed.value().tags.size(), std::size_t{2});
  EXPECT_EQ(parsed.value().tags[0], std::string("wipe"));
  EXPECT_EQ(parsed.value().layout, std::string("ripple"));
  ASSERT_TRUE(parsed.value().default_duration_ms.has_value());
  EXPECT_EQ(*parsed.value().default_duration_ms, std::int64_t{500});
  ASSERT_EQ(parsed.value().params.size(), std::size_t{1});
  EXPECT_EQ(parsed.value().params[0].description, std::string("Wipe angle in degrees."));

  const std::string serialized = yacut::effect::serialize_effect_manifest_json(parsed.value(), false);
  EXPECT_EQ(serialized.find("blend_style"), std::string::npos);
  const auto reparsed = yacut::effect::parse_effect_manifest(serialized);
  ASSERT_TRUE(reparsed.has_value());
  EXPECT_EQ(reparsed.value().display_name, parsed.value().display_name);
  EXPECT_EQ(reparsed.value().description, parsed.value().description);
  EXPECT_EQ(reparsed.value().tags, parsed.value().tags);
  EXPECT_EQ(reparsed.value().layout, std::string("ripple"));
  EXPECT_EQ(reparsed.value().default_duration_ms, std::optional<std::int64_t>{500});
  EXPECT_EQ(reparsed.value().params[0].description, std::string("Wipe angle in degrees."));

  // 3. Invalid layout and non-positive default_duration_ms are rejected.
  EXPECT_EQ(yacut::effect::parse_effect_manifest(R"({
    "schema_version": 1, "id": "x", "kind": "transition", "layout": "overlay",
    "entry_shader": { "glsl": "shaders/main.frag" }
  })")
                .error(),
            ErrorCode::invalid_argument);
  EXPECT_EQ(yacut::effect::parse_effect_manifest(R"({
    "schema_version": 1, "id": "x", "kind": "transition", "default_duration_ms": 0,
    "entry_shader": { "glsl": "shaders/main.frag" }
  })")
                .error(),
            ErrorCode::invalid_argument);
  EXPECT_EQ(yacut::effect::parse_effect_manifest(R"({
    "schema_version": 1, "id": "x", "kind": "transition", "default_duration_ms": -100,
    "entry_shader": { "glsl": "shaders/main.frag" }
  })")
                .error(),
            ErrorCode::invalid_argument);

  // 4. load_effect_manifest_only works on both bare dir and .yafx ZIP without compiling shaders.
  ScopedTempDir tmp("manifest_only");
  const std::filesystem::path dir_pkg = tmp.path / "bare_pkg";
  write_file_bytes(dir_pkg / "package.json", to_bytes(kMetaJson));
  const auto from_dir = yacut::effect::load_effect_manifest_only(dir_pkg);
  ASSERT_TRUE(from_dir.has_value());
  EXPECT_EQ(from_dir.value().id, std::string("com.yacut.builtin.sample_wipe"));
  EXPECT_EQ(from_dir.value().layout, std::string("ripple"));

  const std::filesystem::path zip_pkg = tmp.path / "sample_wipe.yafx";
  write_file_bytes(zip_pkg, build_store_zip({{"manifest.json", to_bytes(serialized)}}));
  const auto from_zip = yacut::effect::load_effect_manifest_only(zip_pkg);
  ASSERT_TRUE(from_zip.has_value());
  EXPECT_EQ(from_zip.value().id, std::string("com.yacut.builtin.sample_wipe"));
  EXPECT_EQ(from_zip.value().layout, std::string("ripple"));
  EXPECT_EQ(from_zip.value().params[0].description, std::string("Wipe angle in degrees."));
}
