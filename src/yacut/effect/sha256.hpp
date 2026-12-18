// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 零外部依赖纯 C++20 SHA-256（FIPS 180-4），用于 .yafx 资源包内容指纹与去重缓存。

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace yacut::effect {

class Sha256 {
 public:
  Sha256() noexcept;

  void reset() noexcept;
  void update(std::span<const std::byte> data) noexcept;
  void update(std::span<const std::uint8_t> data) noexcept;
  void update(std::string_view text) noexcept;

  // 结束当前哈希并输出 32 字节摘要（调用后若需复用请调用 reset()）。
  std::array<std::uint8_t, 32> finalize_bytes() noexcept;
  // 结束当前哈希并输出 64 字符小写十六进制摘要。
  std::string finalize_hex();

 private:
  void transform(const std::uint8_t block[64]) noexcept;

  std::array<std::uint32_t, 8> state_{};
  std::array<std::uint8_t, 64> buffer_{};
  std::size_t buffer_len_ = 0;
  std::uint64_t total_bits_ = 0;
};

std::array<std::uint8_t, 32> sha256_bytes(std::span<const std::byte> data) noexcept;
std::string sha256_hex(std::span<const std::byte> data);
std::string sha256_hex(std::string_view text);

}  // namespace yacut::effect
