// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/vector/vector_shader.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "include/core/SkColor.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkData.h"
#include "include/core/SkMatrix.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPoint.h"
#include "include/core/SkShader.h"
#include "include/core/SkSize.h"
#include "include/core/SkString.h"
#include "include/core/SkTileMode.h"
#include "include/effects/SkGradientShader.h"
#include "include/effects/SkPerlinNoiseShader.h"
#include "include/effects/SkRuntimeEffect.h"

#include "yacut/core/color_math.hpp"
#include "yacut/vector/skia_interop_internal.hpp"

namespace yacut::vector {
namespace {

constexpr std::size_t kMaxCachedRuntimeSkslEffects = 128U;

// 轻量内联 FIPS 180-4 SHA-256（避免 yacut_vector 反向依赖 yacut_effect）。
using Sha256Digest = std::array<std::uint8_t, 32>;

constexpr std::array<std::uint32_t, 64> kSha256K = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U,
    0xab1c5ed5U, 0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU,
    0x9bdc06a7U, 0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU,
    0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
    0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
    0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U, 0xa2bfe8a1U, 0xa81a664bU,
    0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U,
    0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U,
    0xc67178f2U,
};

constexpr std::uint32_t rotr32(std::uint32_t x, unsigned n) noexcept {
  return (x >> n) | (x << (32U - n));
}

void sha256_transform(std::array<std::uint32_t, 8>& st, const std::uint8_t block[64]) noexcept {
  std::uint32_t w[64]{};
  for (std::size_t i = 0; i < 16U; ++i) {
    w[i] = (static_cast<std::uint32_t>(block[i * 4U]) << 24U) |
           (static_cast<std::uint32_t>(block[i * 4U + 1U]) << 16U) |
           (static_cast<std::uint32_t>(block[i * 4U + 2U]) << 8U) |
           static_cast<std::uint32_t>(block[i * 4U + 3U]);
  }
  for (std::size_t i = 16U; i < 64U; ++i) {
    const std::uint32_t s0 = rotr32(w[i - 15U], 7U) ^ rotr32(w[i - 15U], 18U) ^ (w[i - 15U] >> 3U);
    const std::uint32_t s1 = rotr32(w[i - 2U], 17U) ^ rotr32(w[i - 2U], 19U) ^ (w[i - 2U] >> 10U);
    w[i] = w[i - 16U] + s0 + w[i - 7U] + s1;
  }

  std::uint32_t a = st[0];
  std::uint32_t b = st[1];
  std::uint32_t c = st[2];
  std::uint32_t d = st[3];
  std::uint32_t e = st[4];
  std::uint32_t f = st[5];
  std::uint32_t g = st[6];
  std::uint32_t h = st[7];

  for (std::size_t i = 0; i < 64U; ++i) {
    const std::uint32_t s1 = rotr32(e, 6U) ^ rotr32(e, 11U) ^ rotr32(e, 25U);
    const std::uint32_t ch = (e & f) ^ ((~e) & g);
    const std::uint32_t t1 = h + s1 + ch + kSha256K[i] + w[i];
    const std::uint32_t s0 = rotr32(a, 2U) ^ rotr32(a, 13U) ^ rotr32(a, 22U);
    const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    const std::uint32_t t2 = s0 + maj;
    h = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }

  st[0] += a;
  st[1] += b;
  st[2] += c;
  st[3] += d;
  st[4] += e;
  st[5] += f;
  st[6] += g;
  st[7] += h;
}

Sha256Digest compute_sha256(std::string_view text) noexcept {
  std::array<std::uint32_t, 8> st = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                                     0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
  const auto* ptr = reinterpret_cast<const std::uint8_t*>(text.data());
  std::size_t rem = text.size();
  while (rem >= 64U) {
    sha256_transform(st, ptr);
    ptr += 64U;
    rem -= 64U;
  }
  std::uint8_t tail[128]{};
  if (rem > 0U) {
    std::memcpy(tail, ptr, rem);
  }
  tail[rem] = 0x80U;
  const std::size_t pad_blocks = (rem < 56U) ? 1U : 2U;
  const std::uint64_t bit_len = static_cast<std::uint64_t>(text.size()) * 8ULL;
  const std::size_t len_off = pad_blocks * 64U - 8U;
  for (std::size_t i = 0; i < 8U; ++i) {
    tail[len_off + i] = static_cast<std::uint8_t>((bit_len >> ((7U - i) * 8U)) & 0xFFU);
  }
  sha256_transform(st, tail);
  if (pad_blocks == 2U) {
    sha256_transform(st, tail + 64U);
  }
  Sha256Digest out{};
  for (std::size_t i = 0; i < 8U; ++i) {
    out[i * 4U] = static_cast<std::uint8_t>((st[i] >> 24U) & 0xFFU);
    out[i * 4U + 1U] = static_cast<std::uint8_t>((st[i] >> 16U) & 0xFFU);
    out[i * 4U + 2U] = static_cast<std::uint8_t>((st[i] >> 8U) & 0xFFU);
    out[i * 4U + 3U] = static_cast<std::uint8_t>(st[i] & 0xFFU);
  }
  return out;
}

struct Sha256DigestHash {
  std::size_t operator()(const Sha256Digest& d) const noexcept {
    std::size_t h = 0;
    std::memcpy(&h, d.data(), sizeof(h));
    return h;
  }
};

class RuntimeSkslCache {
 public:
  SkRuntimeEffect::Result get_or_compile(std::string_view sksl_source) {
    const Sha256Digest key = compute_sha256(sksl_source);
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (auto it = index_.find(key); it != index_.end()) {
        ++hit_count_;
        lru_.splice(lru_.begin(), lru_, it->second);
        SkRuntimeEffect::Result res;
        res.effect = it->second->second;
        return res;
      }
    }

    SkRuntimeEffect::Result compiled =
        SkRuntimeEffect::MakeForShader(SkString(sksl_source.data(), sksl_source.size()));
    if (!compiled.effect) {
      return compiled;
    }

    {
      std::lock_guard<std::mutex> lock(mu_);
      ++compile_count_;
      if (auto it = index_.find(key); it != index_.end()) {
        lru_.splice(lru_.begin(), lru_, it->second);
        compiled.effect = it->second->second;
        return compiled;
      }
      lru_.emplace_front(key, compiled.effect);
      index_.emplace(key, lru_.begin());
      while (lru_.size() > kMaxCachedRuntimeSkslEffects) {
        index_.erase(lru_.back().first);
        lru_.pop_back();
      }
    }
    return compiled;
  }

  std::size_t size() noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    return lru_.size();
  }

  std::uint64_t compile_count() noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    return compile_count_;
  }

  std::uint64_t hit_count() noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    return hit_count_;
  }

  void clear() noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    index_.clear();
    lru_.clear();
    compile_count_ = 0;
    hit_count_ = 0;
  }

 private:
  std::mutex mu_;
  using Entry = std::pair<Sha256Digest, sk_sp<SkRuntimeEffect>>;
  std::list<Entry> lru_;
  std::unordered_map<Sha256Digest, std::list<Entry>::iterator, Sha256DigestHash> index_;
  std::uint64_t compile_count_ = 0;
  std::uint64_t hit_count_ = 0;
};

RuntimeSkslCache& global_sksl_cache() {
  static RuntimeSkslCache cache;
  return cache;
}

SkTileMode to_sk_tile_mode(VectorTileMode mode) noexcept {
  switch (mode) {
    case VectorTileMode::repeat:
      return SkTileMode::kRepeat;
    case VectorTileMode::mirror:
      return SkTileMode::kMirror;
    case VectorTileMode::decal:
      return SkTileMode::kDecal;
    case VectorTileMode::clamp:
    default:
      return SkTileMode::kClamp;
  }
}

bool build_gradient_stops(const std::vector<VectorGradientStop>& stops,
                          std::vector<SkColor4f>& out_colors,
                          std::vector<SkScalar>& out_positions) {
  if (stops.empty()) {
    return false;
  }
  struct SortedStop {
    float pos;
    SkColor4f color;
  };
  std::vector<SortedStop> sorted;
  sorted.reserve(std::max<std::size_t>(2U, stops.size()));
  for (const VectorGradientStop& st : stops) {
    if (!std::isfinite(st.offset) || !std::isfinite(st.color.r) || !std::isfinite(st.color.g) ||
        !std::isfinite(st.color.b) || !std::isfinite(st.color.a)) {
      return false;
    }
    sorted.push_back(SortedStop{
        std::clamp(st.offset, 0.0F, 1.0F),
        SkColor4f{st.color.r, st.color.g, st.color.b, std::clamp(st.color.a, 0.0F, 1.0F)},
    });
  }
  std::stable_sort(sorted.begin(), sorted.end(),
                   [](const SortedStop& a, const SortedStop& b) { return a.pos < b.pos; });
  if (sorted.size() == 1U) {
    sorted.push_back(SortedStop{1.0F, sorted.front().color});
    sorted.front().pos = 0.0F;
  }

  out_colors.clear();
  out_positions.clear();
  out_colors.reserve(sorted.size());
  out_positions.reserve(sorted.size());
  for (const SortedStop& st : sorted) {
    out_colors.push_back(st.color);
    out_positions.push_back(st.pos);
  }
  return true;
}

bool sksl_uniform_type_info(SkRuntimeEffect::Uniform::Type type, bool& out_is_int,
                            std::size_t& out_components) noexcept {
  switch (type) {
    case SkRuntimeEffect::Uniform::Type::kFloat:
      out_is_int = false;
      out_components = 1U;
      return true;
    case SkRuntimeEffect::Uniform::Type::kFloat2:
      out_is_int = false;
      out_components = 2U;
      return true;
    case SkRuntimeEffect::Uniform::Type::kFloat3:
      out_is_int = false;
      out_components = 3U;
      return true;
    case SkRuntimeEffect::Uniform::Type::kFloat4:
    case SkRuntimeEffect::Uniform::Type::kFloat2x2:
      out_is_int = false;
      out_components = 4U;
      return true;
    case SkRuntimeEffect::Uniform::Type::kFloat3x3:
      out_is_int = false;
      out_components = 9U;
      return true;
    case SkRuntimeEffect::Uniform::Type::kFloat4x4:
      out_is_int = false;
      out_components = 16U;
      return true;
    case SkRuntimeEffect::Uniform::Type::kInt:
      out_is_int = true;
      out_components = 1U;
      return true;
    case SkRuntimeEffect::Uniform::Type::kInt2:
      out_is_int = true;
      out_components = 2U;
      return true;
    case SkRuntimeEffect::Uniform::Type::kInt3:
      out_is_int = true;
      out_components = 3U;
      return true;
    case SkRuntimeEffect::Uniform::Type::kInt4:
      out_is_int = true;
      out_components = 4U;
      return true;
  }
  return false;
}

float srgb_extended_to_linear(float v) noexcept {
  if (v < 0.0F) {
    return -srgb_extended_to_linear(-v);
  }
  if (v <= 1.0F) {
    return core::color_math::srgb_to_linear(v);
  }
  // > 1.0 extended-range sRGB / HDR values: never clamp to 1.0!
  return std::pow((v + 0.055F) / 1.055F, 2.4F);
}

}  // namespace

struct VectorShader::Impl {
  sk_sp<SkShader> shader;
};

VectorShader::VectorShader(std::shared_ptr<const Impl> impl) noexcept : impl_(std::move(impl)) {}

bool VectorShader::valid() const noexcept { return impl_ != nullptr && impl_->shader != nullptr; }

core::Expected<VectorShader> VectorShader::make_runtime_sksl(
    std::string_view sksl_source, std::span<const VectorSkslUniformValue> uniforms,
    std::span<const VectorSkslChildBinding> children, std::string* error_out) {
  auto fail = [&](std::string msg) -> core::Expected<VectorShader> {
    if (error_out != nullptr) {
      *error_out = std::move(msg);
    }
    return core::ErrorCode::invalid_argument;
  };

  if (sksl_source.empty()) {
    return fail("SkSL shader source must not be empty");
  }

  SkRuntimeEffect::Result compiled = global_sksl_cache().get_or_compile(sksl_source);
  if (!compiled.effect) {
    return fail(std::string(compiled.errorText.c_str(), compiled.errorText.size()));
  }

  const sk_sp<SkRuntimeEffect>& effect = compiled.effect;
  sk_sp<SkData> uniform_data = SkData::MakeZeroInitialized(effect->uniformSize());
  auto* raw_bytes = static_cast<std::uint8_t*>(uniform_data->writable_data());

  for (const VectorSkslUniformValue& val : uniforms) {
    const SkRuntimeEffect::Uniform* u = effect->findUniform(val.name);
    if (u == nullptr) {
      return fail("unknown SkSL uniform '" + val.name + "'");
    }

    bool target_is_int = false;
    std::size_t elem_components = 0U;
    if (!sksl_uniform_type_info(u->type, target_is_int, elem_components)) {
      return fail("unsupported SkSL uniform type for '" + val.name + "'");
    }
    const std::size_t elem_count =
        u->isArray() ? static_cast<std::size_t>(std::max(1, u->count)) : 1U;
    const std::size_t needed = elem_components * elem_count;

    if (target_is_int) {
      std::vector<std::int32_t> packed_ints;
      packed_ints.reserve(needed);
      if (!val.ints.empty()) {
        if (val.ints.size() != needed) {
          return fail("SkSL int uniform '" + val.name + "' expects " + std::to_string(needed) +
                      " component(s), got " + std::to_string(val.ints.size()));
        }
        packed_ints = val.ints;
      } else if (!val.is_int && val.floats.size() == needed) {
        for (float fv : val.floats) {
          if (!std::isfinite(fv)) {
            return fail("non-finite value for SkSL int uniform '" + val.name + "'");
          }
          packed_ints.push_back(static_cast<std::int32_t>(std::lround(fv)));
        }
      } else {
        return fail("type or dimension mismatch for SkSL int uniform '" + val.name + "'");
      }
      const std::size_t byte_len = needed * sizeof(std::int32_t);
      if (byte_len != u->sizeInBytes() || u->offset + byte_len > uniform_data->size()) {
        return fail("internal size mismatch for SkSL int uniform '" + val.name + "'");
      }
      std::memcpy(raw_bytes + u->offset, packed_ints.data(), byte_len);
    } else {
      if (val.is_int && val.floats.empty()) {
        return fail("SkSL float uniform '" + val.name + "' cannot bind integer-only value");
      }
      std::vector<float> packed_floats = val.floats;
      // Allow "#RRGGBB" (4 floats with alpha=1) to bind to a vec3/half3 color uniform cleanly.
      if (val.is_srgb_color && needed == 3U && packed_floats.size() == 4U) {
        packed_floats.resize(3U);
      }
      if (packed_floats.size() != needed) {
        return fail("SkSL uniform '" + val.name + "' expects " + std::to_string(needed) +
                    " float component(s), got " + std::to_string(packed_floats.size()));
      }
      for (float fv : packed_floats) {
        if (!std::isfinite(fv)) {
          return fail("non-finite float for SkSL uniform '" + val.name + "'");
        }
      }
      // Note on color space handling:
      // - When SkSL uniform has layout(color) (u->isColor()), Skia's SkRuntimeShader expects
      //   unpremultiplied extended-range sRGB in uniform_data and automatically transforms it
      //   to the target SkSurface's working SkColorSpace (e.g. MakeSRGBLinear on RGBA16F).
      // - When SkSL uniform does NOT have layout(color) and caller passed an sRGB color
      //   (is_srgb_color == true, e.g. "#38BDF8"), convert RGB to linear extended space here.
      if (val.is_srgb_color && !u->isColor()) {
        const std::size_t rgb_n = std::min<std::size_t>(3U, packed_floats.size());
        for (std::size_t c = 0; c < rgb_n; ++c) {
          packed_floats[c] = srgb_extended_to_linear(packed_floats[c]);
        }
      }
      const std::size_t byte_len = needed * sizeof(float);
      if (byte_len != u->sizeInBytes() || u->offset + byte_len > uniform_data->size()) {
        return fail("internal size mismatch for SkSL uniform '" + val.name + "'");
      }
      std::memcpy(raw_bytes + u->offset, packed_floats.data(), byte_len);
    }
  }

  std::vector<SkRuntimeEffect::ChildPtr> child_ptrs(effect->children().size());
  for (const VectorSkslChildBinding& cb : children) {
    const SkRuntimeEffect::Child* c_info = effect->findChild(cb.name);
    if (c_info == nullptr) {
      return fail("unknown SkSL child shader '" + cb.name + "'");
    }
    if (c_info->type != SkRuntimeEffect::ChildType::kShader) {
      return fail("SkSL child '" + cb.name + "' is not a shader uniform");
    }
    if (!cb.shader.valid()) {
      return fail("invalid child VectorShader bound to '" + cb.name + "'");
    }
    child_ptrs[static_cast<std::size_t>(c_info->index)] = cb.shader.impl()->shader;
  }

  sk_sp<SkShader> sk_shader = effect->makeShader(
      std::move(uniform_data),
      SkSpan<const SkRuntimeEffect::ChildPtr>(child_ptrs.data(), child_ptrs.size()), nullptr);
  if (!sk_shader) {
    return fail("SkRuntimeEffect::makeShader failed");
  }

  auto impl = std::make_shared<Impl>();
  impl->shader = std::move(sk_shader);
  return VectorShader(std::move(impl));
}

VectorShader VectorShader::make_noise(const VectorNoiseOptions& options) {
  const float fx =
      (std::isfinite(options.freq_x) && options.freq_x >= 0.0F) ? options.freq_x : 0.02F;
  const float fy =
      (std::isfinite(options.freq_y) && options.freq_y >= 0.0F) ? options.freq_y : 0.02F;
  const int octaves = std::clamp(options.octaves, 1, 16);
  const float seed = std::isfinite(options.seed) ? options.seed : 0.0F;

  const SkISize tile_sz = SkISize::Make(options.tile_width, options.tile_height);
  const SkISize* tile_ptr =
      (options.tile_width > 0 && options.tile_height > 0) ? &tile_sz : nullptr;

  sk_sp<SkShader> sk_shader =
      (options.kind == VectorNoiseKind::turbulence)
          ? SkShaders::MakeTurbulence(fx, fy, octaves, seed, tile_ptr)
          : SkShaders::MakeFractalNoise(fx, fy, octaves, seed, tile_ptr);
  if (!sk_shader) {
    return VectorShader{};
  }
  auto impl = std::make_shared<Impl>();
  impl->shader = std::move(sk_shader);
  return VectorShader(std::move(impl));
}

VectorShader VectorShader::make_linear_gradient(const VectorLinearGradient& grad,
                                                VectorTileMode tile_mode,
                                                bool colors_are_linear) {
  if (!std::isfinite(grad.x0) || !std::isfinite(grad.y0) || !std::isfinite(grad.x1) ||
      !std::isfinite(grad.y1)) {
    return VectorShader{};
  }
  std::vector<SkColor4f> colors;
  std::vector<SkScalar> positions;
  if (!build_gradient_stops(grad.stops, colors, positions)) {
    return VectorShader{};
  }
  const SkPoint pts[2] = {SkPoint::Make(grad.x0, grad.y0), SkPoint::Make(grad.x1, grad.y1)};
  sk_sp<SkColorSpace> cs =
      colors_are_linear ? SkColorSpace::MakeSRGBLinear() : SkColorSpace::MakeSRGB();
  sk_sp<SkShader> sk_shader = SkGradientShader::MakeLinear(
      pts, colors.data(), std::move(cs), positions.data(), static_cast<int>(colors.size()),
      to_sk_tile_mode(tile_mode));
  if (!sk_shader) {
    return VectorShader{};
  }
  auto impl = std::make_shared<Impl>();
  impl->shader = std::move(sk_shader);
  return VectorShader(std::move(impl));
}

VectorShader VectorShader::make_radial_gradient(const VectorRadialGradient& grad) {
  if (!std::isfinite(grad.cx) || !std::isfinite(grad.cy) || !std::isfinite(grad.radius) ||
      grad.radius <= 0.0F) {
    return VectorShader{};
  }
  std::vector<SkColor4f> colors;
  std::vector<SkScalar> positions;
  if (!build_gradient_stops(grad.stops, colors, positions)) {
    return VectorShader{};
  }
  sk_sp<SkColorSpace> cs =
      grad.colors_are_linear ? SkColorSpace::MakeSRGBLinear() : SkColorSpace::MakeSRGB();
  sk_sp<SkShader> sk_shader = SkGradientShader::MakeRadial(
      SkPoint::Make(grad.cx, grad.cy), grad.radius, colors.data(), std::move(cs), positions.data(),
      static_cast<int>(colors.size()), to_sk_tile_mode(grad.tile_mode));
  if (!sk_shader) {
    return VectorShader{};
  }
  auto impl = std::make_shared<Impl>();
  impl->shader = std::move(sk_shader);
  return VectorShader(std::move(impl));
}

VectorShader VectorShader::make_sweep_gradient(const VectorSweepGradient& grad) {
  if (!std::isfinite(grad.cx) || !std::isfinite(grad.cy) || !std::isfinite(grad.start_angle_deg) ||
      !std::isfinite(grad.end_angle_deg) || grad.end_angle_deg <= grad.start_angle_deg) {
    return VectorShader{};
  }
  std::vector<SkColor4f> colors;
  std::vector<SkScalar> positions;
  if (!build_gradient_stops(grad.stops, colors, positions)) {
    return VectorShader{};
  }
  sk_sp<SkColorSpace> cs =
      grad.colors_are_linear ? SkColorSpace::MakeSRGBLinear() : SkColorSpace::MakeSRGB();
  sk_sp<SkShader> sk_shader = SkGradientShader::MakeSweep(
      grad.cx, grad.cy, colors.data(), std::move(cs), positions.data(),
      static_cast<int>(colors.size()), to_sk_tile_mode(grad.tile_mode), grad.start_angle_deg,
      grad.end_angle_deg, /*flags=*/0, /*localMatrix=*/nullptr);
  if (!sk_shader) {
    return VectorShader{};
  }
  auto impl = std::make_shared<Impl>();
  impl->shader = std::move(sk_shader);
  return VectorShader(std::move(impl));
}

VectorShader VectorShader::with_local_transform(float tx, float ty, float sx, float sy,
                                                float rotate_deg) const {
  if (!valid() || !std::isfinite(tx) || !std::isfinite(ty) || !std::isfinite(sx) ||
      !std::isfinite(sy) || !std::isfinite(rotate_deg)) {
    return VectorShader{};
  }
  SkMatrix m;
  m.setTranslate(tx, ty);
  if (std::fabs(rotate_deg) > 1e-6F) {
    m.preRotate(rotate_deg);
  }
  if (std::fabs(sx - 1.0F) > 1e-6F || std::fabs(sy - 1.0F) > 1e-6F) {
    m.preScale(sx, sy);
  }
  sk_sp<SkShader> transformed = impl_->shader->makeWithLocalMatrix(m);
  if (!transformed) {
    return VectorShader{};
  }
  auto next_impl = std::make_shared<Impl>();
  next_impl->shader = std::move(transformed);
  return VectorShader(std::move(next_impl));
}

std::size_t VectorShader::runtime_sksl_cache_size() noexcept {
  return global_sksl_cache().size();
}

std::uint64_t VectorShader::runtime_sksl_compile_count() noexcept {
  return global_sksl_cache().compile_count();
}

std::uint64_t VectorShader::runtime_sksl_cache_hit_count() noexcept {
  return global_sksl_cache().hit_count();
}

void VectorShader::clear_runtime_sksl_cache() noexcept { global_sksl_cache().clear(); }

namespace internal {

void apply_vector_shader_to_paint(const VectorShader& shader, SkPaint* paint) noexcept {
  if (paint != nullptr && shader.valid()) {
    paint->setShader(shader.impl()->shader);
  }
}

}  // namespace internal
}  // namespace yacut::vector
