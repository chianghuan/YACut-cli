// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// SPIR-V 二进制运行期门禁校验器（零外部依赖纯 C++20）：
// 按 docs/effect_package_design.md 第 3.2 节四道门禁约束：
// 1. Magic == 0x07230203，长度 >= 20 字节且 4 字节对齐；
// 2. SPIR-V Version ∈ [1.0 (0x00010000), 1.3 (0x00010300)]（锁定 Vulkan 1.1 Core 基线）；
// 3. 扫描 OpCapability (opcode 17) 与 OpExtension (opcode 10) 白名单：
//    仅允许基础 Shader / Matrix / Sampled1D / Image1D，拦截 Float64 / Int64 / Geometry /
//    Tessellation / RuntimeDescriptorArray / Subgroup* 及任意未知扩展；
// 4. 资源配额校验：UBO <= 16384 字节，纹理绑定数 <= 8。

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#include "yacut/core/error.hpp"

namespace yacut::effect {

inline constexpr std::uint32_t kSpirvMagic = 0x07230203U;
inline constexpr std::uint32_t kMinSpirvVersion = 0x00010000U;  // SPIR-V 1.0
inline constexpr std::uint32_t kMaxSpirvVersion = 0x00010300U;  // SPIR-V 1.3
inline constexpr std::uint32_t kMaxSpirvWords = 65536U;         // 64K words anti-unroll-bomb cap
inline constexpr std::uint32_t kMaxUboSizeBytes = 16384U;       // 16 KB
inline constexpr std::uint32_t kMaxTextureBindings = 8U;

// 检查单个 SPIR-V Capability ID 是否在 Vulkan 1.1 移动端通用白名单内。
bool is_allowed_spirv_capability(std::uint32_t capability_id) noexcept;

// 校验 SPIR-V 二进制及关联资源配额；不合规则返回 core::ErrorCode::unsupported_format。
core::Status validate_spirv_binary(std::span<const std::byte> spv_bytes,
                                   std::uint32_t ubo_size_bytes = 0,
                                   std::uint32_t texture_count = 0,
                                   std::string* error_detail = nullptr);

}  // namespace yacut::effect
