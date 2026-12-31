// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "yacut/core/color_math.hpp"
#include "yacut/core/cube_lut.hpp"
#include "yacut/editor/ops/ops.hpp"

namespace yacut::editor {
namespace {

core::NodeOutputs make_effect_fallback_outputs(OpContext& ctx, const core::FrameRef& passthrough,
                                               core::PortIndex expected_outputs) {
  if (expected_outputs <= 1U) {
    return core::NodeOutputs::single(passthrough);
  }
  std::vector<core::FrameRef> ports;
  ports.reserve(expected_outputs);
  ports.push_back(passthrough);
  const core::FrameRef transparent = ctx.make_transparent_fallback_frame();
  for (core::PortIndex p = 1U; p < expected_outputs; ++p) {
    ports.push_back(transparent);
  }
  return core::NodeOutputs::multi(std::move(ports));
}

bool read_scalar_arg(const core::EvaluatedValue& val, float& out) noexcept {
  if (const auto* d = std::get_if<double>(&val)) {
    if (std::isfinite(*d)) {
      out = static_cast<float>(*d);
      return true;
    }
  } else if (const auto* i = std::get_if<std::int64_t>(&val)) {
    out = static_cast<float>(*i);
    return true;
  }
  return false;
}

bool read_vec3_arg(const core::EvaluatedValue& val, std::array<float, 3>& out) noexcept {
  if (const auto* v3 = std::get_if<core::Vec3>(&val)) {
    if (std::isfinite(v3->x) && std::isfinite(v3->y) && std::isfinite(v3->z)) {
      out = {static_cast<float>(v3->x), static_cast<float>(v3->y), static_cast<float>(v3->z)};
      return true;
    }
  }
  return false;
}

// 与 assets/effects_src/builtin/levels/shaders/levels.frag 完全一致的 ACEScct Log Levels 数学。
inline float apply_levels_gamma_ch(float x, float inv_gamma) noexcept {
  if (x <= 0.0F) {
    return 0.0F;
  }
  if (x <= 1.0F) {
    return std::pow(x, inv_gamma);
  }
  return 1.0F + (x - 1.0F) * std::min(inv_gamma, 2.0F);
}

inline std::array<float, 3> apply_acescct_levels(std::array<float, 3> lin, float in_black,
                                                 float in_white, float gamma, float out_black,
                                                 float out_white) noexcept {
  constexpr float kAcesB = core::color_math::kAcesCctB;
  constexpr float kAcesWhite = 0.5547945205479452F;
  constexpr float kAcesSpan = kAcesWhite - kAcesB;

  const float in_b = std::clamp(in_black, -0.2F, 0.5F);
  const float in_w = std::clamp(in_white, 0.5F, 1.5F);
  const float in_span = std::max(in_w - in_b, 1e-4F);
  const float inv_gamma = 1.0F / std::clamp(gamma, 0.25F, 4.0F);
  const float out_b = std::clamp(out_black, 0.0F, 0.5F);
  const float out_w = std::clamp(out_white, 0.5F, 1.2F);

  std::array<float, 3> out{};
  for (std::size_t ch = 0; ch < 3U; ++ch) {
    const float cct = core::color_math::acescct_encode(std::max(lin[ch], 0.0F));
    const float p = (cct - kAcesB) / kAcesSpan;
    const float x = (p - in_b) / in_span;
    const float g = apply_levels_gamma_ch(x, inv_gamma);
    const float p_out = out_b + g * (out_w - out_b);
    const float cct_out = std::min(p_out * kAcesSpan + kAcesB, 1.05F);
    out[ch] = std::max(core::color_math::acescct_decode(cct_out), 0.0F);
  }
  return out;
}

inline std::uint8_t float_to_u8(float v) noexcept {
  return static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0F, 1.0F) * 255.0F));
}

core::FrameRef render_color_grade_cpu(OpContext& ctx, const hal::GpuTexture& src_tex,
                                      const hal::ColorGradeRequest& req) {
  if (src_tex.native_texture == nullptr || src_tex.width == 0 || src_tex.height == 0) {
    return {};
  }
  if (src_tex.format != hal::PixelFormat::bgra8 && src_tex.format != hal::PixelFormat::rgba8) {
    return {};
  }

  core::FrameBufferPool& pool = ctx.cpu_bgra_pool(src_tex.width, src_tex.height);
  core::BufferHandle dst_handle = pool.acquire();
  if (!dst_handle.valid()) {
    return {};
  }
  auto* dst_storage = hal::texture_storage_cast<CpuTextureStorage>(dst_handle.data());
  if (dst_storage == nullptr) {
    return {};
  }
  dst_storage->color = req.output_color;

  const auto* src_bytes = static_cast<const std::uint8_t*>(src_tex.native_texture);
  std::uint8_t* dst_bytes = dst_storage->pixels.data();
  const bool src_is_bgra = (src_tex.format == hal::PixelFormat::bgra8);
  const std::uint32_t src_tf = core::color_math::transfer_code(src_tex.color.transfer);
  const std::uint32_t dst_tf = core::color_math::transfer_code(req.output_color.transfer);
  const bool src_is_linear = (src_tf == core::color_math::kTransferLinear);
  const bool dst_is_linear = (dst_tf == core::color_math::kTransferLinear);

  const std::array<float, 3> wb{std::max(req.wb_gain[0], 0.0F), std::max(req.wb_gain[1], 0.0F),
                                std::max(req.wb_gain[2], 0.0F)};
  const float lut_amt = std::clamp(req.lut_intensity, 0.0F, 1.0F);
  const float amt = std::clamp(req.intensity, 0.0F, 1.0F);
  const core::BakedColorLut3D* lut =
      (req.apply_lut && req.color_lut != nullptr && req.color_lut->valid() && lut_amt > 1e-6F)
          ? req.color_lut.get()
          : nullptr;

  const std::size_t pixel_count =
      static_cast<std::size_t>(src_tex.width) * static_cast<std::size_t>(src_tex.height);
  for (std::size_t i = 0; i < pixel_count; ++i) {
    const std::size_t off = i * 4U;
    const float a = static_cast<float>(src_bytes[off + 3U]) * (1.0F / 255.0F);
    if (a <= 1e-5F) {
      dst_bytes[off + 0U] = 0;
      dst_bytes[off + 1U] = 0;
      dst_bytes[off + 2U] = 0;
      dst_bytes[off + 3U] = 0;
      continue;
    }
    const float r_raw =
        static_cast<float>(src_bytes[off + (src_is_bgra ? 2U : 0U)]) * (1.0F / 255.0F);
    const float g_raw = static_cast<float>(src_bytes[off + 1U]) * (1.0F / 255.0F);
    const float b_raw =
        static_cast<float>(src_bytes[off + (src_is_bgra ? 0U : 2U)]) * (1.0F / 255.0F);

    // Unpremultiply.
    const float inv_a = 1.0F / a;
    std::array<float, 3> orig_lin{std::max(r_raw * inv_a, 0.0F), std::max(g_raw * inv_a, 0.0F),
                                  std::max(b_raw * inv_a, 0.0F)};
    if (!src_is_linear) {
      orig_lin[0] = core::color_math::to_linear(orig_lin[0], src_tf);
      orig_lin[1] = core::color_math::to_linear(orig_lin[1], src_tf);
      orig_lin[2] = core::color_math::to_linear(orig_lin[2], src_tf);
    }

    std::array<float, 3> lin = orig_lin;
    if (req.apply_wb) {
      lin[0] *= wb[0];
      lin[1] *= wb[1];
      lin[2] *= wb[2];
    }
    if (req.apply_levels) {
      lin = apply_acescct_levels(lin, req.in_black, req.in_white, req.gamma, req.out_black,
                                 req.out_white);
    }
    if (lut != nullptr) {
      const std::array<float, 3> lut_lin =
          core::evaluate_look_lut(*lut, req.lut_space, lin[0], lin[1], lin[2]);
      for (std::size_t ch = 0; ch < 3U; ++ch) {
        lin[ch] = lin[ch] + (std::max(lut_lin[ch], 0.0F) - lin[ch]) * lut_amt;
      }
    }

    std::array<float, 3> final_lin{};
    for (std::size_t ch = 0; ch < 3U; ++ch) {
      final_lin[ch] =
          std::max(orig_lin[ch] + (std::max(lin[ch], 0.0F) - orig_lin[ch]) * amt, 0.0F);
    }

    std::array<float, 3> out_rgb = final_lin;
    if (!dst_is_linear) {
      out_rgb[0] = core::color_math::from_linear(std::clamp(final_lin[0], 0.0F, 1.0F), dst_tf);
      out_rgb[1] = core::color_math::from_linear(std::clamp(final_lin[1], 0.0F, 1.0F), dst_tf);
      out_rgb[2] = core::color_math::from_linear(std::clamp(final_lin[2], 0.0F, 1.0F), dst_tf);
    }

    // Re-premultiply and write BGRA8 (CpuTextureStorage format).
    dst_bytes[off + 0U] = float_to_u8(out_rgb[2] * a);
    dst_bytes[off + 1U] = float_to_u8(out_rgb[1] * a);
    dst_bytes[off + 2U] = float_to_u8(out_rgb[0] * a);
    dst_bytes[off + 3U] = src_bytes[off + 3U];
  }
  return core::FrameRef(std::move(dst_handle));
}

core::Task<core::NodeOutputs> eval_builtin_color_grade(OpContext& ctx, const core::EffectOp& op,
                                                       const core::FrameRef& input_frame,
                                                       const core::VideoToken& token,
                                                       core::PortIndex min_outputs) {
  const auto* tex = input_frame.as<hal::GpuTexture>();
  if (tex == nullptr || tex->width == 0 || tex->height == 0) {
    co_return make_effect_fallback_outputs(ctx, input_frame, min_outputs);
  }

  hal::ColorGradeRequest req{};
  req.input = input_frame;
  req.wb_gain = {1.0F, 1.0F, 1.0F};
  req.in_black = 0.0F;
  req.in_white = 1.0F;
  req.gamma = 1.0F;
  req.out_black = 0.0F;
  req.out_white = 1.0F;
  req.lut_space = core::LookLutSpace::srgb;
  req.lut_intensity = 1.0F;
  req.intensity = 1.0F;

  for (const core::NamedEvaluatedParam& arg : op.evaluated_args) {
    if (arg.name == "wb_gain") {
      read_vec3_arg(arg.value, req.wb_gain);
    } else if (arg.name == "in_black") {
      read_scalar_arg(arg.value, req.in_black);
    } else if (arg.name == "in_white") {
      read_scalar_arg(arg.value, req.in_white);
    } else if (arg.name == "gamma") {
      read_scalar_arg(arg.value, req.gamma);
    } else if (arg.name == "out_black") {
      read_scalar_arg(arg.value, req.out_black);
    } else if (arg.name == "out_white") {
      read_scalar_arg(arg.value, req.out_white);
    } else if (arg.name == "lut_space") {
      if (const auto* s = std::get_if<std::string>(&arg.value)) {
        if (const auto parsed = core::parse_look_lut_space(*s); parsed.has_value()) {
          req.lut_space = *parsed;
        }
      }
    } else if (arg.name == "lut_intensity") {
      read_scalar_arg(arg.value, req.lut_intensity);
    } else if (arg.name == "intensity") {
      read_scalar_arg(arg.value, req.intensity);
    }
  }

  req.intensity = std::clamp(req.intensity, 0.0F, 1.0F);
  req.lut_intensity = std::clamp(req.lut_intensity, 0.0F, 1.0F);
  if (req.intensity <= 1e-6F) {
    co_return make_effect_fallback_outputs(ctx, input_frame, min_outputs);
  }

  constexpr float kEps = 1e-6F;
  req.apply_wb = (std::fabs(req.wb_gain[0] - 1.0F) > kEps ||
                  std::fabs(req.wb_gain[1] - 1.0F) > kEps ||
                  std::fabs(req.wb_gain[2] - 1.0F) > kEps);
  req.apply_levels = (std::fabs(req.in_black) > kEps ||
                      std::fabs(req.in_white - 1.0F) > kEps ||
                      std::fabs(req.gamma - 1.0F) > kEps ||
                      std::fabs(req.out_black) > kEps ||
                      std::fabs(req.out_white - 1.0F) > kEps);

  const hal::ColorInfo work_color = ctx.working_color();
  if (op.lut_asset_id != 0 && req.lut_intensity > kEps) {
    req.color_lut = ctx.resolve_look_lut(op.lut_asset_id, req.lut_space, work_color.primaries);
    req.apply_lut = (req.color_lut != nullptr && req.color_lut->valid());
  }

  // Pass-through short-circuit: WB / Levels / Look LUT 全为单位或禁用时零 GPU/CPU Pass 直通。
  if (!req.apply_wb && !req.apply_levels && !req.apply_lut) {
    co_return make_effect_fallback_outputs(ctx, input_frame, min_outputs);
  }

  req.output = ctx.output_descriptor(tex->width, tex->height);
  req.output_color = work_color;
  req.pts = token.timeline_ts;
  req.epoch = token.context.epoch;

  hal::IColorGradeRenderer* gpu_grade = ctx.renderer.color_grade_renderer();
  if (gpu_grade != nullptr && tex->kind != hal::TextureKind::cpu_buffer) {
    auto rendered = co_await gpu_grade->render(req, token);
    if (rendered && rendered.value().frame.valid()) {
      co_return make_effect_fallback_outputs(ctx, std::move(rendered.value().frame), min_outputs);
    }
    if (!rendered && (rendered.error() == core::ErrorCode::cancelled || token.cancelled())) {
      co_return core::NodeOutputs::cancelled();
    }
    co_return make_effect_fallback_outputs(ctx, input_frame, min_outputs);
  }

  // CPU 路径：单 Pass 精确对拍。
  core::FrameRef cpu_out = render_color_grade_cpu(ctx, *tex, req);
  if (cpu_out.valid()) {
    co_return make_effect_fallback_outputs(ctx, std::move(cpu_out), min_outputs);
  }
  co_return make_effect_fallback_outputs(ctx, input_frame, min_outputs);
}

}  // namespace

core::Task<core::NodeOutputs> eval_effect(OpContext& ctx, const core::EffectOp& op,
                                          std::span<const core::EvaluatedInput> inputs,
                                          const core::VideoToken& token,
                                          core::PortIndex expected_outputs) {
  if (inputs.empty()) {
    co_return core::NodeOutputs::missing();
  }
  if (inputs[0].status != core::ExecStatus::ok || !inputs[0].frame.valid()) {
    co_return inputs[0].status == core::ExecStatus::ok
        ? core::NodeOutputs::missing()
        : core::NodeOutputs::status_only(inputs[0].status, inputs[0].error);
  }
  const core::PortIndex min_outputs = std::max<core::PortIndex>(1U, expected_outputs);
  if (op.bypass) {
    co_return make_effect_fallback_outputs(ctx, inputs[0].frame, min_outputs);
  }
  if (op.builtin_name == "color_grade") {
    co_return co_await eval_builtin_color_grade(ctx, op, inputs[0].frame, token, min_outputs);
  }
  if (op.package_asset_id == 0) {
    co_return make_effect_fallback_outputs(ctx, inputs[0].frame, min_outputs);
  }

  const auto* tex = inputs[0].frame.as<hal::GpuTexture>();
  if (tex == nullptr || tex->width == 0 || tex->height == 0) {
    co_return make_effect_fallback_outputs(ctx, inputs[0].frame, min_outputs);
  }

  const YafxExecRequest exec_req{
      .package_asset_id = op.package_asset_id,
      .output_width = tex->width,
      .output_height = tex->height,
      .progress = op.progress,
      .duration_sec = op.duration_sec,
      .evaluated_args = op.evaluated_args,
      .input_a = inputs[0].frame,
      .input_b = {},
      .log_tag = "effect",
      .fallback_desc = "pass-through",
  };
  auto rendered = co_await execute_yafx_package_multi(ctx, exec_req, token);
  if (rendered && !rendered.value().empty()) {
    std::vector<core::FrameRef> ports = std::move(rendered.value());
    if (ports.size() < min_outputs) {
      const core::FrameRef transparent = ctx.make_transparent_fallback_frame();
      while (ports.size() < min_outputs) {
        ports.push_back(transparent);
      }
    }
    if (ports.size() == 1U) {
      co_return core::NodeOutputs::single(std::move(ports[0]));
    }
    co_return core::NodeOutputs::multi(std::move(ports));
  }
  if (!rendered && (rendered.error() == core::ErrorCode::cancelled || token.cancelled())) {
    co_return core::NodeOutputs::cancelled();
  }
  // 渲染器不支持或特效包加载失败时平滑透传原帧（多出口补全透明兜底帧），不中断播放与导出。
  co_return make_effect_fallback_outputs(ctx, inputs[0].frame, min_outputs);
}

}  // namespace yacut::editor
