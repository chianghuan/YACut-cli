// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/effect/spirv_validator.hpp"

#include <string>

namespace yacut::effect {
namespace {

constexpr std::uint32_t kOpExtension = 10U;
constexpr std::uint32_t kOpCapability = 17U;

// Khronos SPIR-V Unified Spec Capability IDs
constexpr std::uint32_t kCapMatrix = 0U;
constexpr std::uint32_t kCapShader = 1U;
constexpr std::uint32_t kCapSampled1D = 43U;
constexpr std::uint32_t kCapImage1D = 44U;

inline std::uint32_t read_le32(std::span<const std::byte> bytes, std::size_t word_index) noexcept {
  const std::size_t off = word_index * 4U;
  return static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[off])) |
         (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[off + 1U])) << 8U) |
         (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[off + 2U])) << 16U) |
         (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[off + 3U])) << 24U);
}

std::string extract_spirv_string(std::span<const std::byte> bytes, std::size_t start_word,
                                 std::size_t word_count) {
  std::string out;
  out.reserve(word_count * 4U);
  for (std::size_t w = 0; w < word_count; ++w) {
    const std::uint32_t val = read_le32(bytes, start_word + w);
    for (unsigned b = 0; b < 4U; ++b) {
      const char ch = static_cast<char>((val >> (b * 8U)) & 0xFFU);
      if (ch == '\0') {
        return out;
      }
      out.push_back(ch);
    }
  }
  return out;
}

core::Status fail(std::string* detail, std::string msg) {
  if (detail != nullptr) {
    *detail = std::move(msg);
  }
  return core::ErrorCode::unsupported_format;
}

}  // namespace

bool is_allowed_spirv_capability(std::uint32_t capability_id) noexcept {
  switch (capability_id) {
    case kCapMatrix:
    case kCapShader:
    case kCapSampled1D:
    case kCapImage1D:
      return true;
    default:
      return false;
  }
}

core::Status validate_spirv_binary(std::span<const std::byte> spv_bytes,
                                   std::uint32_t ubo_size_bytes,
                                   std::uint32_t texture_count,
                                   std::string* error_detail) {
  if (ubo_size_bytes > kMaxUboSizeBytes) {
    return fail(error_detail, "UBO size " + std::to_string(ubo_size_bytes) +
                                  " exceeds max allowed " + std::to_string(kMaxUboSizeBytes));
  }
  if (texture_count > kMaxTextureBindings) {
    return fail(error_detail, "Texture binding count " + std::to_string(texture_count) +
                                  " exceeds max allowed " + std::to_string(kMaxTextureBindings));
  }

  if (spv_bytes.size() < 20U || (spv_bytes.size() % 4U) != 0U) {
    return fail(error_detail, "SPIR-V binary too small or not 4-byte aligned");
  }

  const std::uint32_t magic = read_le32(spv_bytes, 0U);
  if (magic != kSpirvMagic) {
    return fail(error_detail, "Invalid SPIR-V magic number");
  }

  const std::uint32_t version = read_le32(spv_bytes, 1U);
  if ((version & 0xFF0000FFU) != 0U || version < kMinSpirvVersion || version > kMaxSpirvVersion) {
    const std::uint32_t major = (version >> 16U) & 0xFFU;
    const std::uint32_t minor = (version >> 8U) & 0xFFU;
    return fail(error_detail, "Unsupported SPIR-V version " + std::to_string(major) + "." +
                                  std::to_string(minor) + " (must be 1.0..1.3)");
  }

  const std::size_t total_words = spv_bytes.size() / 4U;
  if (total_words > kMaxSpirvWords) {
    return fail(error_detail, "SPIR-V word count " + std::to_string(total_words) +
                                  " exceeds max allowed " + std::to_string(kMaxSpirvWords));
  }
  std::size_t cursor = 5U;
  while (cursor < total_words) {
    const std::uint32_t header = read_le32(spv_bytes, cursor);
    const std::uint32_t instr_words = header >> 16U;
    const std::uint32_t opcode = header & 0xFFFFU;

    if (instr_words == 0U || cursor + instr_words > total_words) {
      return fail(error_detail, "Truncated or malformed SPIR-V instruction stream");
    }

    if (opcode == kOpCapability) {
      if (instr_words != 2U) {
        return fail(error_detail, "Malformed OpCapability instruction");
      }
      const std::uint32_t cap = read_le32(spv_bytes, cursor + 1U);
      if (!is_allowed_spirv_capability(cap)) {
        return fail(error_detail, "Disallowed SPIR-V OpCapability id=" + std::to_string(cap));
      }
    } else if (opcode == kOpExtension) {
      if (instr_words < 2U) {
        return fail(error_detail, "Malformed OpExtension instruction");
      }
      const std::string ext = extract_spirv_string(spv_bytes, cursor + 1U, instr_words - 1U);
      return fail(error_detail, "Disallowed SPIR-V OpExtension: " + ext);
    }

    cursor += instr_words;
  }

  return {};
}

}  // namespace yacut::effect
