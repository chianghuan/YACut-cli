// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Cross-platform deterministic fuzz corpus & mutation runner for CTest.
// Used when YACUT_FUZZER_ENGINE=standalone (GCC / MinGW / MSVC / Clang without
// libFuzzer). When YACUT_FUZZER_ENGINE=libfuzzer, Clang supplies its own main.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <string_view>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

namespace {

std::vector<std::uint8_t> read_file_bytes(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    return {};
  }
  return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
}

std::vector<std::uint8_t> mutate_bytes(const std::vector<std::uint8_t>& src,
                                       std::mt19937_64& rng) {
  std::vector<std::uint8_t> out = src;
  const int ops = 1 + static_cast<int>(rng() % 4ULL);
  for (int i = 0; i < ops; ++i) {
    const std::uint64_t kind = rng() % 5ULL;
    if (kind == 0ULL && !out.empty()) {
      // Bit flip
      const std::size_t idx = static_cast<std::size_t>(rng() % out.size());
      out[idx] ^= static_cast<std::uint8_t>(1U << (rng() % 8ULL));
    } else if (kind == 1ULL && !out.empty()) {
      // Byte overwrite with interesting boundary values
      constexpr std::uint8_t kInteresting[] = {0x00, 0x01, 0x7F, 0x80, 0xFF, '"', '{', '}', '[', ']'};
      const std::size_t idx = static_cast<std::size_t>(rng() % out.size());
      out[idx] = kInteresting[rng() % (sizeof(kInteresting) / sizeof(kInteresting[0]))];
    } else if (kind == 2ULL && out.size() > 1U) {
      // Truncate
      const std::size_t new_len = static_cast<std::size_t>(rng() % out.size());
      out.resize(new_len);
    } else if (kind == 3ULL && out.size() < 4096U) {
      // Insert random byte
      const std::size_t idx = out.empty() ? 0U : static_cast<std::size_t>(rng() % (out.size() + 1U));
      out.insert(out.begin() + static_cast<std::ptrdiff_t>(idx),
                 static_cast<std::uint8_t>(rng() & 0xFFULL));
    } else if (!out.empty()) {
      // Delete single byte
      const std::size_t idx = static_cast<std::size_t>(rng() % out.size());
      out.erase(out.begin() + static_cast<std::ptrdiff_t>(idx));
    }
  }
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  std::size_t mutate_count = 300U;
  std::uint64_t seed = 0x5941435554ULL;  // "YACUT"
  std::vector<std::filesystem::path> inputs;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--mutate" && i + 1 < argc) {
      mutate_count = static_cast<std::size_t>(std::strtoull(argv[++i], nullptr, 10));
    } else if (arg == "--seed" && i + 1 < argc) {
      seed = static_cast<std::uint64_t>(std::strtoull(argv[++i], nullptr, 10));
    } else {
      inputs.emplace_back(argv[i]);
    }
  }

  std::vector<std::vector<std::uint8_t>> seeds;
  // Built-in minimal edge cases
  seeds.push_back({});
  seeds.push_back({0x00});
  seeds.push_back({0xFF, 0xFF, 0xFF, 0xFF});
  seeds.push_back({'{' , '}'});

  for (const auto& p : inputs) {
    std::error_code ec;
    if (std::filesystem::is_directory(p, ec)) {
      std::vector<std::filesystem::path> dir_files;
      for (const auto& entry : std::filesystem::directory_iterator(p, ec)) {
        if (entry.is_regular_file(ec)) {
          dir_files.push_back(entry.path());
        }
      }
      std::sort(dir_files.begin(), dir_files.end());
      for (const auto& fp : dir_files) {
        seeds.push_back(read_file_bytes(fp));
      }
    } else if (std::filesystem::is_regular_file(p, ec)) {
      seeds.push_back(read_file_bytes(p));
    }
  }

  std::size_t executed = 0;
  for (const auto& buf : seeds) {
    LLVMFuzzerTestOneInput(buf.empty() ? nullptr : buf.data(), buf.size());
    ++executed;
  }

  std::mt19937_64 rng(seed);
  for (std::size_t i = 0; i < mutate_count && !seeds.empty(); ++i) {
    const auto& base = seeds[static_cast<std::size_t>(rng() % seeds.size())];
    const auto mutated = mutate_bytes(base, rng);
    LLVMFuzzerTestOneInput(mutated.empty() ? nullptr : mutated.data(), mutated.size());
    ++executed;
  }

  std::cout << "[fuzz-standalone] executed " << executed << " inputs (" << seeds.size()
            << " seeds + " << mutate_count << " mutations) with 0 crashes.\n";
  return 0;
}
