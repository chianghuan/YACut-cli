// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Apple Metal 内置色彩转换（GpuColorConvertStage）、基础合成（CompositorStage）、
// CAMetalLayer 视口上屏与 GPU 回读/NV12 导出计算着色器源码。
//
// 内部工作空间统一约定：
// - Premultiplied Alpha（RGB 已预乘 A）；
// - 支持 rgba16f 线性工作空间（dst_transfer == 0）与 bgra8/rgba8 SDR 工作空间；
// - 精确区分 sRGB 与 BT.709 传递函数（与 core/color_math.hpp 编码一致）。

namespace yacut::platform::apple {

inline constexpr const char* kMetalColorConvertAndComposeShaderSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct ColorConvertUniforms {
  float y_offset;
  float y_scale;
  float r_v;
  float g_u;
  float g_v;
  float b_u;
  float chroma_scale;
  uint32_t rotation_cw;
  uint32_t flip_horizontal;
  uint32_t apply_gamut;
  uint32_t src_transfer;      // 0=linear, 1=bt709, 2=srgb, 3=pq, 4=hlg
  uint32_t dst_transfer;      // 0=linear, 1=bt709, 2=srgb
  uint32_t src_premultiplied; // 0=straight, 1=premultiplied
  uint32_t dst_premultiplied; // 0=straight, 1=premultiplied
  float sample_scale;
  float chroma_zero;
  float4 gamut_row0;
  float4 gamut_row1;
  float4 gamut_row2;
  float hdr_peak_nits;
  uint32_t preserve_hdr_linear;
  float lut_size;
  uint32_t lut_shaper;
};

struct ColorVertexOut {
  float4 position [[position]];
  float2 uv;
};

vertex ColorVertexOut mf_color_vertex(uint vid [[vertex_id]]) {
  const float2 pos[3] = {
      float2(-1.0,  1.0),
      float2( 3.0,  1.0),
      float2(-1.0, -3.0),
  };
  const float2 uv[3] = {
      float2(0.0, 0.0),
      float2(2.0, 0.0),
      float2(0.0, 2.0),
  };
  ColorVertexOut out;
  out.position = float4(pos[vid], 0.0, 1.0);
  out.uv = uv[vid];
  return out;
}

static inline float2 apply_orientation_uv(float2 uv, uint32_t rotation_cw,
                                          uint32_t flip_horizontal) {
  float2 src = uv;
  if (rotation_cw == 90u) {
    src = float2(uv.y, 1.0 - uv.x);
  } else if (rotation_cw == 180u) {
    src = float2(1.0 - uv.x, 1.0 - uv.y);
  } else if (rotation_cw == 270u) {
    src = float2(1.0 - uv.y, uv.x);
  }
  if (flip_horizontal != 0u) {
    src.x = 1.0 - src.x;
  }
  return src;
}

static inline float srgb_to_linear_ch(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v <= 0.04045) ? (v / 12.92) : pow((v + 0.055) / 1.055, 2.4);
}

static inline float linear_to_srgb_ch(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v <= 0.0031308) ? (v * 12.92) : (1.055 * pow(v, 1.0 / 2.4) - 0.055);
}

static inline float bt709_to_linear_ch(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v < 0.081) ? (v / 4.5) : pow((v + 0.099) / 1.099, 1.0 / 0.45);
}

static inline float linear_to_bt709_ch(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v < 0.018) ? (v * 4.5) : (1.099 * pow(v, 0.45) - 0.099);
}

static inline float pq_to_nits(float v) {
  const float m1 = 2610.0 / 16384.0;
  const float m2 = 2523.0 / 4096.0 * 128.0;
  const float c1 = 3424.0 / 4096.0;
  const float c2 = 2413.0 / 4096.0 * 32.0;
  const float c3 = 2392.0 / 4096.0 * 32.0;
  v = clamp(v, 0.0, 1.0);
  if (v <= 0.0) return 0.0;
  float p = pow(v, 1.0 / m2);
  float num = max(p - c1, 0.0);
  float den = max(c2 - c3 * p, 1e-6);
  return 10000.0 * pow(num / den, 1.0 / m1);
}

static inline float nits_to_pq(float nits) {
  const float m1 = 2610.0 / 16384.0;
  const float m2 = 2523.0 / 4096.0 * 128.0;
  const float c1 = 3424.0 / 4096.0;
  const float c2 = 2413.0 / 4096.0 * 32.0;
  const float c3 = 2392.0 / 4096.0 * 32.0;
  float y = clamp(nits / 10000.0, 0.0, 1.0);
  if (y <= 0.0) return 0.0;
  float ym1 = pow(y, m1);
  return pow((c1 + c2 * ym1) / (1.0 + c3 * ym1), m2);
}

static inline float hlg_oetf_inv(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v <= 0.5) ? (v * v / 3.0) : ((exp((v - 0.55991073) / 0.17883277) + 0.28466892) / 12.0);
}

static inline float3 hlg_rgb_to_nits(float3 c) {
  float3 s = float3(hlg_oetf_inv(c.r), hlg_oetf_inv(c.g), hlg_oetf_inv(c.b));
  float ys = dot(float3(0.2627, 0.6780, 0.0593), s);
  float ootf = (ys > 1e-7) ? (1000.0 * pow(ys, 0.2)) : 0.0;
  return s * ootf;
}

static inline float bt2390_tonemap_nits(float nits, float src_peak_nits) {
  const float kSdrWhite = 203.0;
  if (nits <= 0.0) return 0.0;
  float peak = clamp(src_peak_nits, kSdrWhite, 10000.0);
  if (peak <= kSdrWhite + 1.0) return min(nits, kSdrWhite);
  float e_src_max = nits_to_pq(peak);
  float e_dst_max = nits_to_pq(kSdrWhite);
  float e1 = nits_to_pq(nits);
  float e2 = min(e1 / max(e_src_max, 1e-6), 1.0);
  float max_lum = e_dst_max / max(e_src_max, 1e-6);
  float ks = max(0.0, 1.5 * max_lum - 0.5);
  float e3 = e2;
  if (e2 > ks && ks < 1.0) {
    float span = 1.0 - ks;
    float t = clamp((e2 - ks) / span, 0.0, 1.0);
    float t2 = t * t;
    float t3 = t2 * t;
    e3 = (2.0 * t3 - 3.0 * t2 + 1.0) * ks + (t3 - 2.0 * t2 + t) * span +
         (-2.0 * t3 + 3.0 * t2) * max_lum;
  }
  float e4 = min(e3 * e_src_max, e_dst_max);
  return clamp(pq_to_nits(e4), 0.0, kSdrWhite);
}

static inline float3 hdr_to_sdr_linear_rgb(float3 rgb, uint32_t src_tf, float peak_nits) {
  float3 nits = (src_tf == 3u)
                    ? float3(pq_to_nits(rgb.r), pq_to_nits(rgb.g), pq_to_nits(rgb.b))
                    : hlg_rgb_to_nits(rgb);
  float peak_ch = max(nits.r, max(nits.g, nits.b));
  if (peak_ch <= 1e-6) return float3(0.0);
  float mapped = bt2390_tonemap_nits(peak_ch, peak_nits);
  float scale = (mapped / peak_ch) / 203.0;
  return clamp(nits * scale, 0.0, 1.0);
}

static inline float3 gamut_clip_preserve_luma(float3 lin) {
  float min_c = min(lin.r, min(lin.g, lin.b));
  if (min_c < 0.0) {
    float luma = max(dot(float3(0.2126, 0.7152, 0.0722), lin), 0.0);
    if (luma <= 1e-6) return float3(0.0);
    float t = luma / (luma - min_c);
    lin = mix(float3(luma), lin, t);
  }
  return clamp(lin, 0.0, 1.0);
}

static inline float3 to_linear_rgb(float3 c, uint32_t code) {
  if (code == 0u) return c;
  if (code == 2u) {
    return float3(srgb_to_linear_ch(c.r), srgb_to_linear_ch(c.g), srgb_to_linear_ch(c.b));
  }
  return float3(bt709_to_linear_ch(c.r), bt709_to_linear_ch(c.g), bt709_to_linear_ch(c.b));
}

static inline float3 from_linear_rgb(float3 c, uint32_t code) {
  if (code == 0u) return c;
  if (code == 2u) {
    return float3(linear_to_srgb_ch(c.r), linear_to_srgb_ch(c.g), linear_to_srgb_ch(c.b));
  }
  return float3(linear_to_bt709_ch(c.r), linear_to_bt709_ch(c.g), linear_to_bt709_ch(c.b));
}

static inline float acescct_encode_ch(float lin) {
  if (lin <= 0.0078125) {
    return 10.5402377416545 * lin + 0.0729055341958355;
  }
  return (log2(lin) + 9.72) / 17.52;
}

static inline float3 acescct_encode_vec3(float3 c) {
  return float3(acescct_encode_ch(c.r), acescct_encode_ch(c.g), acescct_encode_ch(c.b));
}

static inline float3 convert_color_space(float3 rgb, constant ColorConvertUniforms& u,
                                         texture3d<float> color_lut, sampler linear_sampler) {
  if (u.lut_size > 1.0) {
    float3 inp = (u.lut_shaper != 0u) ? acescct_encode_vec3(rgb) : clamp(rgb, 0.0, 1.0);
    float3 uvw = (clamp(inp, 0.0, 1.0) * (u.lut_size - 1.0) + 0.5) / u.lut_size;
    float3 mapped = color_lut.sample(linear_sampler, uvw).rgb;
    if (u.dst_transfer == 0u) {
      return mapped;
    }
    return from_linear_rgb(clamp(mapped, 0.0, 1.0), u.dst_transfer);
  }
  rgb = clamp(rgb, 0.0, 1.0);
  const bool is_hdr = (u.src_transfer == 3u) || (u.src_transfer == 4u);
  const bool hdr_passthrough = (u.preserve_hdr_linear != 0u) && (u.dst_transfer == 0u);
  const bool need_linear = is_hdr || (u.apply_gamut != 0u) || (u.src_transfer != u.dst_transfer);
  if (!need_linear) {
    return rgb;
  }
  float3 lin;
  if (is_hdr) {
    if (hdr_passthrough) {
      float3 nits = (u.src_transfer == 3u)
                        ? float3(pq_to_nits(rgb.r), pq_to_nits(rgb.g), pq_to_nits(rgb.b))
                        : hlg_rgb_to_nits(rgb);
      lin = max(nits / 203.0, float3(0.0));
    } else {
      lin = hdr_to_sdr_linear_rgb(rgb, u.src_transfer, u.hdr_peak_nits);
    }
  } else {
    lin = to_linear_rgb(rgb, u.src_transfer);
  }
  if (u.apply_gamut != 0u) {
    lin = float3(dot(u.gamut_row0.xyz, lin),
                 dot(u.gamut_row1.xyz, lin),
                 dot(u.gamut_row2.xyz, lin));
    if (hdr_passthrough) {
      lin = max(lin, float3(0.0));
    } else {
      lin = is_hdr ? gamut_clip_preserve_luma(lin) : max(lin, float3(0.0));
    }
  }
  if (u.dst_transfer == 0u) {
    return lin;
  }
  return from_linear_rgb(clamp(lin, 0.0, 1.0), u.dst_transfer);
}

static inline float3 yuv_to_rgb(float y_raw, float u_raw, float v_raw,
                                constant ColorConvertUniforms& u,
                                texture3d<float> color_lut, sampler linear_sampler) {
  float y = (y_raw * u.sample_scale - u.y_offset) * u.y_scale;
  float cb = (u_raw * u.sample_scale - u.chroma_zero) * u.chroma_scale;
  float cr = (v_raw * u.sample_scale - u.chroma_zero) * u.chroma_scale;
  float r = y + u.r_v * cr;
  float g = y + u.g_u * cb + u.g_v * cr;
  float b = y + u.b_u * cb;
  return convert_color_space(float3(r, g, b), u, color_lut, linear_sampler);
}

fragment float4 mf_convert_nv12(ColorVertexOut in [[stage_in]],
                                texture2d<float> tex_y [[texture(0)]],
                                texture2d<float> tex_uv [[texture(1)]],
                                texture3d<float> color_lut [[texture(4)]],
                                sampler linear_sampler [[sampler(0)]],
                                constant ColorConvertUniforms& u [[buffer(0)]]) {
  float2 uv = apply_orientation_uv(in.uv, u.rotation_cw, u.flip_horizontal);
  float y = tex_y.sample(linear_sampler, uv).r;
  float2 c = tex_uv.sample(linear_sampler, uv).rg;
  return float4(yuv_to_rgb(y, c.x, c.y, u, color_lut, linear_sampler), 1.0);
}

fragment float4 mf_convert_yuv420p(ColorVertexOut in [[stage_in]],
                                   texture2d<float> tex_y [[texture(0)]],
                                   texture2d<float> tex_u [[texture(1)]],
                                   texture2d<float> tex_v [[texture(2)]],
                                   texture3d<float> color_lut [[texture(4)]],
                                   sampler linear_sampler [[sampler(0)]],
                                   constant ColorConvertUniforms& u [[buffer(0)]]) {
  float2 uv = apply_orientation_uv(in.uv, u.rotation_cw, u.flip_horizontal);
  float y = tex_y.sample(linear_sampler, uv).r;
  float cb = tex_u.sample(linear_sampler, uv).r;
  float cr = tex_v.sample(linear_sampler, uv).r;
  return float4(yuv_to_rgb(y, cb, cr, u, color_lut, linear_sampler), 1.0);
}

fragment float4 mf_convert_yuva(ColorVertexOut in [[stage_in]],
                                texture2d<float> tex_y [[texture(0)]],
                                texture2d<float> tex_u [[texture(1)]],
                                texture2d<float> tex_v [[texture(2)]],
                                texture2d<float> tex_a [[texture(3)]],
                                texture3d<float> color_lut [[texture(4)]],
                                sampler linear_sampler [[sampler(0)]],
                                constant ColorConvertUniforms& u [[buffer(0)]]) {
  float2 uv = apply_orientation_uv(in.uv, u.rotation_cw, u.flip_horizontal);
  float y = tex_y.sample(linear_sampler, uv).r;
  float cb = tex_u.sample(linear_sampler, uv).r;
  float cr = tex_v.sample(linear_sampler, uv).r;
  float a = clamp(tex_a.sample(linear_sampler, uv).r * u.sample_scale, 0.0, 1.0);
  float3 rgb = yuv_to_rgb(y, cb, cr, u, color_lut, linear_sampler);
  if (u.dst_premultiplied != 0u) {
    rgb *= a;
  }
  return float4(rgb, a);
}

fragment float4 mf_convert_rgb(ColorVertexOut in [[stage_in]],
                               texture2d<float> tex_rgb [[texture(0)]],
                               texture3d<float> color_lut [[texture(4)]],
                               sampler linear_sampler [[sampler(0)]],
                               constant ColorConvertUniforms& u [[buffer(0)]]) {
  float2 uv = apply_orientation_uv(in.uv, u.rotation_cw, u.flip_horizontal);
  float4 c = tex_rgb.sample(linear_sampler, uv);
  float a = clamp(c.a, 0.0, 1.0);
  float3 rgb = c.rgb;
  if (u.src_premultiplied != 0u) {
    rgb = (a > 1e-5) ? (rgb / a) : float3(0.0);
  }
  rgb = convert_color_space(rgb, u, color_lut, linear_sampler);
  if (u.dst_premultiplied != 0u) {
    rgb *= a;
  }
  return float4(rgb, a);
}

struct ComposeUniforms {
  float4 col0;
  float4 col1;
  float4 col2;
  float4 col3;
  float2 src_size;
  float2 dst_size;
  float opacity;
  uint32_t multiply_mode;
  uint32_t src_is_straight;
  uint32_t pad1;
  float4 crop_rect;
};

struct ComposeVertexOut {
  float4 position [[position]];
  float2 uv;
};

vertex ComposeVertexOut mf_compose_vertex(uint vid [[vertex_id]],
                                          constant ComposeUniforms& u [[buffer(0)]]) {
  const float2 unit[4] = {
      float2(0.0, 0.0),
      float2(1.0, 0.0),
      float2(0.0, 1.0),
      float2(1.0, 1.0),
  };
  float2 uv = float2(mix(u.crop_rect.x, u.crop_rect.z, unit[vid].x),
                     mix(u.crop_rect.y, u.crop_rect.w, unit[vid].y));
  float2 local = uv * u.src_size;
  float4x4 m = float4x4(u.col0, u.col1, u.col2, u.col3);
  float4 dst = m * float4(local.x, local.y, 0.0, 1.0);
  float ndc_x = (dst.x / u.dst_size.x) * 2.0 - 1.0;
  float ndc_y = 1.0 - (dst.y / u.dst_size.y) * 2.0;

  ComposeVertexOut out;
  out.position = float4(ndc_x, ndc_y, 0.0, 1.0);
  out.uv = uv;
  return out;
}

fragment float4 mf_compose_fragment(ComposeVertexOut in [[stage_in]],
                                    texture2d<float> tex [[texture(0)]],
                                    sampler linear_sampler [[sampler(0)]],
                                    constant ComposeUniforms& u [[buffer(0)]]) {
  float4 c = tex.sample(linear_sampler, in.uv);
  if (u.src_is_straight != 0u) {
    c.rgb *= clamp(c.a, 0.0, 1.0);
  }
  float op = clamp(u.opacity, 0.0, 1.0);
  c *= op;
  if (u.multiply_mode != 0u) {
    // Premultiplied multiply 系数：c.rgb + (1 - c.a) 等价于 mix(1, c_straight, c.a)，无除法。
    return float4(c.rgb + float3(1.0 - clamp(c.a, 0.0, 1.0)), clamp(c.a, 0.0, 1.0));
  }
  return c;
}

struct ComposeBlendUniforms {
  float4 inv_mat;        // [inv00, inv01, inv10, inv11]
  float2 translate;      // [tx, ty]
  float2 src_size;
  float2 dst_size;
  float opacity;
  uint32_t blend_mode;       // 0 = overlay, 1 = soft_light
  uint32_t src_is_straight;  // 0 = premultiplied, 1 = straight
  uint32_t is_linear;        // 0 = SDR [0,1], 1 = linear working space (Linear->sRGB->Blend->Linear)
  float2 pad0;
  float4 crop_rect;          // [u0, v0, u1, v1]
};

static inline float mf_overlay_ch(float b, float s) {
  return (b <= 0.5) ? (2.0 * b * s) : (1.0 - 2.0 * (1.0 - b) * (1.0 - s));
}

static inline float mf_soft_light_ch(float b, float s) {
  if (s <= 0.5) {
    return b - (1.0 - 2.0 * s) * b * (1.0 - b);
  }
  float d = (b <= 0.25) ? (((16.0 * b - 12.0) * b + 4.0) * b) : sqrt(max(b, 0.0));
  return b + (2.0 * s - 1.0) * (d - b);
}

fragment float4 mf_compose_blend_fragment(ColorVertexOut in [[stage_in]],
                                          texture2d<float> src_tex [[texture(0)]],
                                          texture2d<float> dst_tex [[texture(1)]],
                                          sampler linear_sampler [[sampler(0)]],
                                          constant ComposeBlendUniforms& u [[buffer(0)]]) {
  float4 dst = dst_tex.sample(linear_sampler, in.uv);

  float2 dst_px = in.uv * u.dst_size;
  float2 d = dst_px - u.translate;
  float2 src_px = float2(u.inv_mat.x * d.x + u.inv_mat.y * d.y,
                         u.inv_mat.z * d.x + u.inv_mat.w * d.y);
  float2 src_uv = src_px / u.src_size;
  if (src_uv.x < u.crop_rect.x || src_uv.x > u.crop_rect.z ||
      src_uv.y < u.crop_rect.y || src_uv.y > u.crop_rect.w) {
    return dst;
  }

  float4 src = src_tex.sample(linear_sampler, src_uv);
  if (u.src_is_straight != 0u) {
    src.rgb *= clamp(src.a, 0.0, 1.0);
  }
  float op = clamp(u.opacity, 0.0, 1.0);
  src *= op;

  float sa = clamp(src.a, 0.0, 1.0);
  float da = clamp(dst.a, 0.0, 1.0);
  if (sa <= 1e-6) {
    return dst;
  }

  float3 cs = src.rgb / sa;
  float3 cd = (da > 1e-6) ? (dst.rgb / da) : float3(0.0);

  float3 sb = clamp(cd, 0.0, 1.0);
  float3 ss = clamp(cs, 0.0, 1.0);
  if (u.is_linear != 0u) {
    sb = float3(linear_to_srgb_ch(sb.r), linear_to_srgb_ch(sb.g), linear_to_srgb_ch(sb.b));
    ss = float3(linear_to_srgb_ch(ss.r), linear_to_srgb_ch(ss.g), linear_to_srgb_ch(ss.b));
  }

  float3 blended;
  if (u.blend_mode == 0u) {
    blended = float3(mf_overlay_ch(sb.r, ss.r), mf_overlay_ch(sb.g, ss.g),
                     mf_overlay_ch(sb.b, ss.b));
  } else {
    blended = float3(mf_soft_light_ch(sb.r, ss.r), mf_soft_light_ch(sb.g, ss.g),
                     mf_soft_light_ch(sb.b, ss.b));
  }

  if (u.is_linear != 0u) {
    blended = float3(srgb_to_linear_ch(blended.r), srgb_to_linear_ch(blended.g),
                     srgb_to_linear_ch(blended.b));
  }

  float3 out_rgb = sa * da * blended + (1.0 - da) * src.rgb + (1.0 - sa) * dst.rgb;
  float out_a = sa + da * (1.0 - sa);
  return float4(out_rgb, out_a);
}

struct ColorGradeUniforms {
  float4 wb_gain;
  float4 domain_min;
  float4 domain_max;
  float in_black;
  float in_white;
  float gamma;
  float out_black;
  float out_white;
  float lut_intensity;
  float intensity;
  float lut_size;
  uint32_t flags;
  uint32_t lut_space;
  uint32_t src_transfer;
  uint32_t dst_transfer;
};

static inline float cg_apply_gamma_ch(float x, float inv_gamma) {
  if (x <= 0.0) {
    return 0.0;
  }
  if (x <= 1.0) {
    return pow(x, inv_gamma);
  }
  return 1.0 + (x - 1.0) * min(inv_gamma, 2.0);
}

static inline float cg_acescct_decode_ch(float cct) {
  const float ACES_CUT2 = 0.155251141552511;
  const float ACES_A = 10.5402377416545;
  const float ACES_B = 0.0729055341958355;
  if (cct <= ACES_CUT2) {
    return max((cct - ACES_B) / ACES_A, 0.0);
  }
  return exp2(min(cct, 1.05) * 17.52 - 9.72);
}

fragment float4 mf_color_grade_fragment(ColorVertexOut in [[stage_in]],
                                        constant ColorGradeUniforms& u [[buffer(0)]],
                                        texture2d<float> tex_src [[texture(0)]],
                                        texture3d<float> tex_lut [[texture(1)]],
                                        sampler linear_sampler [[sampler(0)]]) {
  float4 src = tex_src.sample(linear_sampler, in.uv);
  float alpha = clamp(src.a, 0.0, 1.0);
  if (alpha <= 1e-5) {
    return float4(0.0);
  }

  float3 unpremult = max(src.rgb / alpha, float3(0.0));
  float3 orig_lin = (u.src_transfer == 0u) ? unpremult : to_linear_rgb(unpremult, u.src_transfer);
  float3 lin = orig_lin;

  // 1. Optional linear white-balance gain.
  if ((u.flags & 1u) != 0u) {
    lin = lin * max(u.wb_gain.xyz, float3(0.0));
  }

  // 2. Optional ACEScct Log2 perceptual levels (matches levels.frag).
  if ((u.flags & 2u) != 0u) {
    const float ACES_B = 0.0729055341958355;
    const float ACES_WHITE = 0.5547945205479452;
    const float ACES_SPAN = ACES_WHITE - ACES_B;

    float3 cct = acescct_encode_vec3(max(lin, float3(0.0)));
    float3 p = (cct - float3(ACES_B)) / ACES_SPAN;

    float in_b = clamp(u.in_black, -0.2, 0.5);
    float in_w = clamp(u.in_white, 0.5, 1.5);
    float in_span = max(in_w - in_b, 1e-4);
    float3 x = (p - float3(in_b)) / in_span;

    float inv_gamma = 1.0 / clamp(u.gamma, 0.25, 4.0);
    float3 g = float3(
        cg_apply_gamma_ch(x.r, inv_gamma),
        cg_apply_gamma_ch(x.g, inv_gamma),
        cg_apply_gamma_ch(x.b, inv_gamma));

    float out_b = clamp(u.out_black, 0.0, 0.5);
    float out_w = clamp(u.out_white, 0.5, 1.2);
    float3 p_out = float3(out_b) + g * (out_w - out_b);
    float3 cct_out = p_out * ACES_SPAN + float3(ACES_B);
    lin = float3(
        cg_acescct_decode_ch(cct_out.r),
        cg_acescct_decode_ch(cct_out.g),
        cg_acescct_decode_ch(cct_out.b));
  }

  // 3. Optional 3D Look LUT (pre-baked linear working-space output).
  if ((u.flags & 4u) != 0u && u.lut_size > 1.0 && u.lut_intensity > 0.0) {
    float3 enc = lin;
    if (u.lut_space == 0u) {
      enc = float3(linear_to_srgb_ch(lin.r), linear_to_srgb_ch(lin.g), linear_to_srgb_ch(lin.b));
    } else if (u.lut_space == 1u) {
      enc = float3(linear_to_bt709_ch(lin.r), linear_to_bt709_ch(lin.g), linear_to_bt709_ch(lin.b));
    } else if (u.lut_space == 2u) {
      enc = acescct_encode_vec3(max(lin, float3(0.0)));
    }
    float3 span = max(u.domain_max.xyz - u.domain_min.xyz, float3(1e-6));
    float3 norm_u = clamp((enc - u.domain_min.xyz) / span, float3(0.0), float3(1.0));
    float3 uvw = (norm_u * (u.lut_size - 1.0) + 0.5) / u.lut_size;
    float3 lut_lin = max(tex_lut.sample(linear_sampler, uvw).rgb, float3(0.0));
    lin = mix(lin, lut_lin, clamp(u.lut_intensity, 0.0, 1.0));
  }

  float amt = clamp(u.intensity, 0.0, 1.0);
  float3 final_lin = max(mix(orig_lin, max(lin, float3(0.0)), amt), float3(0.0));
  float3 out_rgb = (u.dst_transfer == 0u)
                       ? final_lin
                       : from_linear_rgb(clamp(final_lin, float3(0.0), float3(1.0)), u.dst_transfer);
  return float4(out_rgb * alpha, alpha);
}

struct ClaheUniforms {
  uint32_t width;
  uint32_t height;
  uint32_t tiles_x;
  uint32_t tiles_y;
  float clip_limit;
  float strength;
  float global_blend;
  uint32_t src_transfer;
  uint32_t dst_transfer;
  uint32_t pad0;
  uint32_t pad1;
  uint32_t pad2;
};

kernel void mf_clahe_hist(texture2d<float, access::read> tex_src [[texture(0)]],
                          device uint* hist_buf [[buffer(0)]],
                          constant ClaheUniforms& u [[buffer(1)]],
                          uint2 tgid [[threadgroup_position_in_grid]],
                          uint2 tid [[thread_position_in_threadgroup]]) {
  threadgroup atomic_uint s_hist[128];
  const uint lid = tid.y * 16u + tid.x;
  if (lid < 128u) {
    atomic_store_explicit(&s_hist[lid], 0u, memory_order_relaxed);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  const uint tx = tgid.x;
  const uint ty = tgid.y;
  if (tx < u.tiles_x && ty < u.tiles_y) {
    const uint x_start = (tx * u.width) / u.tiles_x;
    const uint x_end = ((tx + 1u) * u.width) / u.tiles_x;
    const uint y_start = (ty * u.height) / u.tiles_y;
    const uint y_end = ((ty + 1u) * u.height) / u.tiles_y;

    for (uint py = y_start + tid.y; py < y_end; py += 16u) {
      for (uint px = x_start + tid.x; px < x_end; px += 16u) {
        float4 src = tex_src.read(uint2(px, py));
        float alpha = clamp(src.a, 0.0, 1.0);
        if (alpha <= 1e-5) {
          continue;
        }
        float3 unpremult = max(src.rgb / alpha, float3(0.0));
        float3 lin = (u.src_transfer == 0u) ? unpremult : to_linear_rgb(unpremult, u.src_transfer);
        float luma = max(0.2126 * lin.r + 0.7152 * lin.g + 0.0722 * lin.b, 0.0);
        float log_l = clamp(acescct_encode_ch(luma), 0.0, 1.0);
        uint bin = min(uint(log_l * 128.0), 127u);
        atomic_fetch_add_explicit(&s_hist[bin], 1u, memory_order_relaxed);
      }
    }
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  if (lid < 128u && tx < u.tiles_x && ty < u.tiles_y) {
    const uint tile_idx = ty * u.tiles_x + tx;
    hist_buf[tile_idx * 128u + lid] = atomic_load_explicit(&s_hist[lid], memory_order_relaxed);
  }
}

kernel void mf_clahe_cdf(const device uint* hist_buf [[buffer(0)]],
                         texture2d<float, access::write> cdf_tex [[texture(0)]],
                         constant ClaheUniforms& u [[buffer(1)]],
                         uint tgid [[threadgroup_position_in_grid]],
                         uint bin [[thread_position_in_threadgroup]]) {
  threadgroup float s_tile[128];
  threadgroup float s_global[128];
  threadgroup float s_tmp[128];

  const uint num_tiles = u.tiles_x * u.tiles_y;
  const uint tile_idx = tgid;
  if (tile_idx >= num_tiles || bin >= 128u) {
    return;
  }

  uint g_cnt = 0u;
  for (uint t = 0u; t < num_tiles; ++t) {
    g_cnt += hist_buf[t * 128u + bin];
  }
  s_tile[bin] = float(hist_buf[tile_idx * 128u + bin]);
  s_global[bin] = float(g_cnt);

  // Reduce tile_total.
  s_tmp[bin] = s_tile[bin];
  threadgroup_barrier(mem_flags::mem_threadgroup);
  for (uint stride = 64u; stride > 0u; stride >>= 1u) {
    if (bin < stride) {
      s_tmp[bin] += s_tmp[bin + stride];
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }
  const float tile_total = s_tmp[0];
  threadgroup_barrier(mem_flags::mem_threadgroup);

  // Reduce global_total.
  s_tmp[bin] = s_global[bin];
  threadgroup_barrier(mem_flags::mem_threadgroup);
  for (uint stride = 64u; stride > 0u; stride >>= 1u) {
    if (bin < stride) {
      s_tmp[bin] += s_tmp[bin + stride];
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }
  const float global_total = s_tmp[0];
  threadgroup_barrier(mem_flags::mem_threadgroup);

  const float inv_bins = 1.0 / 128.0;
  const float tp = (tile_total > 0.0) ? (s_tile[bin] / tile_total) : inv_bins;
  const float gp = (global_total > 0.0) ? (s_global[bin] / global_total) : inv_bins;
  float pdf = mix(tp, gp, clamp(u.global_blend, 0.0, 1.0));

  const float limit = clamp(u.clip_limit, 1.0, 10.0) * inv_bins;
  for (int iter = 0; iter < 2; ++iter) {
    float excess = max(pdf - limit, 0.0);
    pdf = min(pdf, limit);
    s_tmp[bin] = excess;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint stride = 64u; stride > 0u; stride >>= 1u) {
      if (bin < stride) {
        s_tmp[bin] += s_tmp[bin + stride];
      }
      threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    const float total_excess = s_tmp[0];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    pdf += total_excess * inv_bins;
  }

  // Inclusive prefix sum (Hillis-Steele over 128 bins).
  const float p_clamped = max(pdf, 0.0);
  s_tmp[bin] = p_clamped;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  for (uint offset = 1u; offset < 128u; offset <<= 1u) {
    const float prev = (bin >= offset) ? s_tmp[bin - offset] : 0.0;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    s_tmp[bin] += prev;
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }
  const float running = s_tmp[bin];
  const float total = s_tmp[127];
  const float cdf_val = (total > 1e-7)
                            ? clamp((running - 0.5 * p_clamped) / total, 0.0, 1.0)
                            : ((float(bin) + 0.5) * inv_bins);
  cdf_tex.write(float4(cdf_val, 0.0, 0.0, 1.0), uint2(bin, tile_idx));
}

static inline float clahe_sample_cdf(texture2d<float, access::read> tex_cdf, uint tile_idx,
                                     float log_l) {
  const float pos = clamp(log_l, 0.0, 1.0) * 128.0 - 0.5;
  const int b0 = clamp(int(floor(pos)), 0, 127);
  const int b1 = min(b0 + 1, 127);
  const float frac = clamp(pos - float(b0), 0.0, 1.0);
  const float v0 = tex_cdf.read(uint2(uint(b0), tile_idx)).r;
  const float v1 = tex_cdf.read(uint2(uint(b1), tile_idx)).r;
  return mix(v0, v1, frac);
}

fragment float4 mf_clahe_apply_fragment(ColorVertexOut in [[stage_in]],
                                        constant ClaheUniforms& u [[buffer(0)]],
                                        texture2d<float> tex_src [[texture(0)]],
                                        texture2d<float, access::read> tex_cdf [[texture(1)]],
                                        sampler linear_sampler [[sampler(0)]]) {
  float4 src = tex_src.sample(linear_sampler, in.uv);
  float alpha = clamp(src.a, 0.0, 1.0);
  if (alpha <= 1e-5) {
    return float4(0.0);
  }

  float3 unpremult = max(src.rgb / alpha, float3(0.0));
  float3 orig_lin = (u.src_transfer == 0u) ? unpremult : to_linear_rgb(unpremult, u.src_transfer);
  float luma = max(0.2126 * orig_lin.r + 0.7152 * orig_lin.g + 0.0722 * orig_lin.b, 0.0);
  float log_l = clamp(acescct_encode_ch(luma), 0.0, 1.0);

  const int max_tx = int(u.tiles_x) - 1;
  const int max_ty = int(u.tiles_y) - 1;
  const float gx = in.uv.x * float(u.tiles_x) - 0.5;
  const float gy = in.uv.y * float(u.tiles_y) - 0.5;
  const int x0 = clamp(int(floor(gx)), 0, max_tx);
  const int x1 = min(x0 + 1, max_tx);
  const int y0 = clamp(int(floor(gy)), 0, max_ty);
  const int y1 = min(y0 + 1, max_ty);
  const float fx = clamp(gx - float(x0), 0.0, 1.0);
  const float fy = clamp(gy - float(y0), 0.0, 1.0);

  const uint t00 = uint(y0) * u.tiles_x + uint(x0);
  const uint t10 = uint(y0) * u.tiles_x + uint(x1);
  const uint t01 = uint(y1) * u.tiles_x + uint(x0);
  const uint t11 = uint(y1) * u.tiles_x + uint(x1);

  const float c00 = clahe_sample_cdf(tex_cdf, t00, log_l);
  const float c10 = clahe_sample_cdf(tex_cdf, t10, log_l);
  const float c01 = clahe_sample_cdf(tex_cdf, t01, log_l);
  const float c11 = clahe_sample_cdf(tex_cdf, t11, log_l);
  const float log_out = mix(mix(c00, c10, fx), mix(c01, c11, fx), fy);

  const float luma_out = cg_acescct_decode_ch(log_out);
  const float gain = (luma > 1e-5) ? clamp(luma_out / luma, 0.25, 4.0) : 1.0;
  const float3 final_lin = max(mix(orig_lin, orig_lin * gain, clamp(u.strength, 0.0, 1.0)),
                               float3(0.0));
  const float3 out_rgb =
      (u.dst_transfer == 0u)
          ? final_lin
          : from_linear_rgb(clamp(final_lin, float3(0.0), float3(1.0)), u.dst_transfer);
  return float4(out_rgb * alpha, alpha);
}
)MSL";

inline constexpr const char* kMetalPresentShaderSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct PresentUniforms {
  float4 rect_norm; // (x0, y0, x1, y1) in [0,1] viewport space
};

struct PresentFragmentUniforms {
  uint32_t src_transfer; // 0=linear, 1=bt709, 2=srgb
  uint32_t dst_mode;     // 0=sdr_srgb, 1=sdr_bt709, 2=edr_linear (RGBA16F 无裁剪直通)
  uint32_t apply_gamut;  // 0=直通, 1=应用 gamut_row0..2 线性色域 3x3 矩阵
  uint32_t odt_shaper;   // 0=linear/domain, 1=ACEScct log shaper
  float4 gamut_row0;
  float4 gamut_row1;
  float4 gamut_row2;
  float4 odt_domain_min;      // xyz = domain_min, w = odt_lut_size (>1.0 启用 ODT 3D LUT)
  float4 odt_domain_inv_span; // xyz = 1 / (domain_max - domain_min), w = 0
  uint32_t sub_enabled;       // 1 = Post-ODT 字幕显示光线性混合
  uint32_t _sub_pad0;
  uint32_t _sub_pad1;
  uint32_t _sub_pad2;
  float4 sub_rect_uv;         // (u0, v0, du, dv) in video UV [0, 1] space
  float4 sub_gamut_row0;      // xyz = M_709_to_layer_prim row 0, w = reference_white_nits
  float4 sub_gamut_row1;      // xyz = M_709_to_layer_prim row 1, w = 0
  float4 sub_gamut_row2;      // xyz = M_709_to_layer_prim row 2, w = 0
};

struct PresentVertexOut {
  float4 pos [[position]];
  float2 uv;
};

vertex PresentVertexOut mf_present_vs(uint vid [[vertex_id]],
                                      constant PresentUniforms& u [[buffer(0)]]) {
  const float2 unit[4] = {
      float2(0.0, 0.0),
      float2(1.0, 0.0),
      float2(0.0, 1.0),
      float2(1.0, 1.0),
  };
  float2 p = mix(u.rect_norm.xy, u.rect_norm.zw, unit[vid]);
  PresentVertexOut o;
  o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
  o.uv = unit[vid];
  return o;
}

static inline float mf_srgb_to_linear(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v <= 0.04045) ? (v / 12.92) : pow((v + 0.055) / 1.055, 2.4);
}

static inline float mf_bt709_to_linear(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v < 0.081) ? (v / 4.5) : pow((v + 0.099) / 1.099, 1.0 / 0.45);
}

static inline float mf_linear_to_srgb(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v <= 0.0031308) ? (v * 12.92) : (1.055 * pow(v, 1.0 / 2.4) - 0.055);
}

static inline float mf_linear_to_bt709(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v < 0.018) ? (v * 4.5) : (1.099 * pow(v, 0.45) - 0.099);
}

static inline float mf_nits_to_pq(float nits) {
  const float m1 = 2610.0 / 16384.0;
  const float m2 = 2523.0 / 4096.0 * 128.0;
  const float c1 = 3424.0 / 4096.0;
  const float c2 = 2413.0 / 4096.0 * 32.0;
  const float c3 = 2392.0 / 4096.0 * 32.0;
  float y = clamp(nits / 10000.0, 0.0, 1.0);
  if (y <= 0.0) return 0.0;
  float ym1 = pow(y, m1);
  return pow((c1 + c2 * ym1) / (1.0 + c3 * ym1), m2);
}

static inline float mf_pq_to_nits(float v) {
  const float m1 = 2610.0 / 16384.0;
  const float m2 = 2523.0 / 4096.0 * 128.0;
  const float c1 = 3424.0 / 4096.0;
  const float c2 = 2413.0 / 4096.0 * 32.0;
  const float c3 = 2392.0 / 4096.0 * 32.0;
  v = clamp(v, 0.0, 1.0);
  if (v <= 0.0) return 0.0;
  float p = pow(v, 1.0 / m2);
  float num = max(p - c1, 0.0);
  float den = max(c2 - c3 * p, 1e-6);
  return 10000.0 * pow(num / den, 1.0 / m1);
}

static inline float mf_bt2390_tonemap_nits(float nits, float src_peak_nits) {
  const float kSdrWhite = 203.0;
  if (nits <= 0.0) return 0.0;
  float peak = clamp(src_peak_nits, kSdrWhite, 10000.0);
  if (peak <= kSdrWhite + 1.0) return min(nits, kSdrWhite);
  float e_src_max = mf_nits_to_pq(peak);
  float e_dst_max = mf_nits_to_pq(kSdrWhite);
  float e1 = mf_nits_to_pq(nits);
  float e2 = min(e1 / max(e_src_max, 1e-6), 1.0);
  float max_lum = e_dst_max / max(e_src_max, 1e-6);
  float ks = max(0.0, 1.5 * max_lum - 0.5);
  float e3 = e2;
  if (e2 > ks && ks < 1.0) {
    float span = 1.0 - ks;
    float t = clamp((e2 - ks) / span, 0.0, 1.0);
    float t2 = t * t;
    float t3 = t2 * t;
    e3 = (2.0 * t3 - 3.0 * t2 + 1.0) * ks + (t3 - 2.0 * t2 + t) * span +
         (-2.0 * t3 + 3.0 * t2) * max_lum;
  }
  float e4 = min(e3 * e_src_max, e_dst_max);
  return clamp(mf_pq_to_nits(e4), 0.0, kSdrWhite);
}

static inline float mf_dither_tpdf(float2 frag_xy) {
  float r1 = fract(sin(dot(frag_xy, float2(12.9898, 78.233))) * 43758.5453);
  float r2 = fract(sin(dot(frag_xy + float2(37.2, 17.1), float2(12.9898, 78.233))) * 43758.5453);
  return (r1 - r2) / 255.0;
}

static inline float mf_acescct_encode_ch(float lin) {
  if (lin <= 0.0078125) {
    return 10.5402377416545 * lin + 0.0729055341958355;
  }
  return (log2(lin) + 9.72) / 17.52;
}

static inline float3 mf_acescct_encode_vec3(float3 c) {
  return float3(mf_acescct_encode_ch(c.r), mf_acescct_encode_ch(c.g), mf_acescct_encode_ch(c.b));
}

static inline float3 mf_composite_subtitle_present(float3 v_odt, float2 uv,
                                                   texture2d<float> sub_tex, sampler s,
                                                   constant PresentFragmentUniforms& u) {
  if (u.sub_enabled == 0u) return v_odt;
  float2 rel = (uv - u.sub_rect_uv.xy) / max(u.sub_rect_uv.zw, float2(1e-5));
  if (rel.x < 0.0 || rel.x > 1.0 || rel.y < 0.0 || rel.y > 1.0) return v_odt;
  float4 sub = sub_tex.sample(s, rel);
  float sa = clamp(sub.a, 0.0, 1.0);
  if (sa <= 1e-6) return v_odt;
  float3 s_lin709 = float3(mf_srgb_to_linear(sub.r), mf_srgb_to_linear(sub.g), mf_srgb_to_linear(sub.b));
  float3 s_dst = max(float3(dot(u.sub_gamut_row0.xyz, s_lin709),
                            dot(u.sub_gamut_row1.xyz, s_lin709),
                            dot(u.sub_gamut_row2.xyz, s_lin709)),
                     float3(0.0));
  if (u.dst_mode == 2u) {
    float3 s_edr = s_dst * (max(u.sub_gamut_row0.w, 0.0) / 203.0);
    return s_edr * sa + v_odt * (1.0 - sa);
  }
  if (u.dst_mode == 1u) {
    float3 v_lin = float3(mf_bt709_to_linear(v_odt.r), mf_bt709_to_linear(v_odt.g), mf_bt709_to_linear(v_odt.b));
    float3 out_lin = clamp(s_dst * sa + v_lin * (1.0 - sa), 0.0, 1.0);
    return float3(mf_linear_to_bt709(out_lin.r), mf_linear_to_bt709(out_lin.g), mf_linear_to_bt709(out_lin.b));
  }
  float3 v_lin = float3(mf_srgb_to_linear(v_odt.r), mf_srgb_to_linear(v_odt.g), mf_srgb_to_linear(v_odt.b));
  float3 out_lin = clamp(s_dst * sa + v_lin * (1.0 - sa), 0.0, 1.0);
  return float3(mf_linear_to_srgb(out_lin.r), mf_linear_to_srgb(out_lin.g), mf_linear_to_srgb(out_lin.b));
}

fragment float4 mf_present_fs(PresentVertexOut in [[stage_in]],
                              texture2d<float> tex [[texture(0)]],
                              texture3d<float> odt_lut [[texture(1)]],
                              texture2d<float> sub_tex [[texture(2)]],
                              sampler s [[sampler(0)]],
                              constant PresentFragmentUniforms& u [[buffer(0)]]) {
  float3 rgb = tex.sample(s, in.uv).rgb;

  // 显式 ODT 3D LUT 路径（如 ACES 2.0 Display View / 全局 .cube LUT）
  const float odt_lut_size = u.odt_domain_min.w;
  if (odt_lut_size > 1.0) {
    float3 inp = rgb;
    if (u.odt_shaper != 0u) {
      if (u.src_transfer == 2u) {
        inp = float3(mf_srgb_to_linear(inp.r), mf_srgb_to_linear(inp.g), mf_srgb_to_linear(inp.b));
      } else if (u.src_transfer == 1u) {
        inp = float3(mf_bt709_to_linear(inp.r), mf_bt709_to_linear(inp.g), mf_bt709_to_linear(inp.b));
      }
      inp = mf_acescct_encode_vec3(inp);
    } else {
      inp = (inp - u.odt_domain_min.xyz) * u.odt_domain_inv_span.xyz;
    }
    float3 uvw = (clamp(inp, 0.0, 1.0) * (odt_lut_size - 1.0) + 0.5) / odt_lut_size;
    float3 mapped = odt_lut.sample(s, uvw).rgb;
    if (u.dst_mode == 2u) {
      mapped = mf_composite_subtitle_present(mapped, in.uv, sub_tex, s, u);
      return float4(mapped, 1.0);
    }
    mapped = mf_composite_subtitle_present(clamp(mapped, 0.0, 1.0), in.uv, sub_tex, s, u);
    mapped = clamp(mapped + float3(mf_dither_tpdf(in.pos.xy)), 0.0, 1.0);
    return float4(mapped, 1.0);
  }
  // EDR 线性直通路径（MTLPixelFormatRGBA16Float + ExtendedLinear*）：不截断 >1.0 高光、不做 8-bit 抖动。
  if (u.dst_mode == 2u) {
    float3 lin = max(rgb, float3(0.0));
    if (u.src_transfer == 2u) {
      lin = float3(mf_srgb_to_linear(rgb.r), mf_srgb_to_linear(rgb.g), mf_srgb_to_linear(rgb.b));
    } else if (u.src_transfer == 1u) {
      lin = float3(mf_bt709_to_linear(rgb.r), mf_bt709_to_linear(rgb.g), mf_bt709_to_linear(rgb.b));
    }
    if (u.apply_gamut != 0u) {
      lin = float3(dot(u.gamut_row0.xyz, lin),
                   dot(u.gamut_row1.xyz, lin),
                   dot(u.gamut_row2.xyz, lin));
      lin = max(lin, float3(0.0));
    }
    lin = mf_composite_subtitle_present(lin, in.uv, sub_tex, s, u);
    return float4(lin, 1.0);
  }

  // SDR 上屏路径（BGRA8Unorm）：需要色域变换或线性输入时在线性域做 BT.2390 软滚降再转 OETF。
  if (u.src_transfer == 0u || u.apply_gamut != 0u) {
    float3 lin = max(rgb, float3(0.0));
    if (u.src_transfer == 2u) {
      lin = float3(mf_srgb_to_linear(rgb.r), mf_srgb_to_linear(rgb.g), mf_srgb_to_linear(rgb.b));
    } else if (u.src_transfer == 1u) {
      lin = float3(mf_bt709_to_linear(rgb.r), mf_bt709_to_linear(rgb.g), mf_bt709_to_linear(rgb.b));
    }
    if (u.apply_gamut != 0u) {
      lin = float3(dot(u.gamut_row0.xyz, lin),
                   dot(u.gamut_row1.xyz, lin),
                   dot(u.gamut_row2.xyz, lin));
      lin = max(lin, float3(0.0));
    }
    float peak = max(lin.r, max(lin.g, lin.b));
    if (peak > 1.0) {
      float peak_nits = peak * 203.0;
      float mapped = mf_bt2390_tonemap_nits(peak_nits, max(1000.0, peak_nits));
      lin = clamp(lin * (mapped / peak_nits), 0.0, 1.0);
    }
    if (u.dst_mode == 1u) {
      rgb = float3(mf_linear_to_bt709(lin.r), mf_linear_to_bt709(lin.g), mf_linear_to_bt709(lin.b));
    } else {
      rgb = float3(mf_linear_to_srgb(lin.r), mf_linear_to_srgb(lin.g), mf_linear_to_srgb(lin.b));
    }
  }
  rgb = mf_composite_subtitle_present(clamp(rgb, 0.0, 1.0), in.uv, sub_tex, s, u);
  rgb = clamp(rgb + float3(mf_dither_tpdf(in.pos.xy)), 0.0, 1.0);
  return float4(rgb, 1.0);
}
)MSL";

inline constexpr const char* kMetalReadbackShaderSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct ReadbackUniforms {
  uint32_t width;
  uint32_t height;
  uint32_t src_transfer; // 0=linear, 1=bt709, 2=srgb
  uint32_t dst_transfer; // 0=linear, 1=bt709, 2=srgb, 3=pq, 4=hlg
  uint32_t dst_bgra;     // 1=BGRA8, 0=RGBA8 (u8 path)
  uint32_t apply_gamut;  // 1=应用 gamut_row0..2 线性色域矩阵
  float y_offset;
  float y_scale;
  float uv_offset;
  float uv_scale;
  float kr;
  float kg;
  float kb;
  uint32_t unpremultiply;
  float lut_size;        // > 1.0 时启用 3D LUT（ODT / .cube）硬件三线性采样
  uint32_t lut_shaper;   // 1 = ACEScct 对数整形；0 = 按 lut_domain_min/inv_span 线性归一化
  float4 gamut_row0;
  float4 gamut_row1;
  float4 gamut_row2;
  float4 lut_domain_min;
  float4 lut_domain_inv_span;
  uint32_t sub_enabled;
  uint32_t _sub_pad0;
  uint32_t _sub_pad1;
  uint32_t _sub_pad2;
  float4 sub_rect_px;
  float4 sub_gamut_row0;
  float4 sub_gamut_row1;
  float4 sub_gamut_row2;
};

static inline float rb_srgb_to_linear(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v <= 0.04045) ? (v / 12.92) : pow((v + 0.055) / 1.055, 2.4);
}

static inline float rb_bt709_to_linear(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v < 0.081) ? (v / 4.5) : pow((v + 0.099) / 1.099, 1.0 / 0.45);
}

static inline float rb_linear_to_srgb(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v <= 0.0031308) ? (v * 12.92) : (1.055 * pow(v, 1.0 / 2.4) - 0.055);
}

static inline float rb_linear_to_bt709(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v < 0.018) ? (v * 4.5) : (1.099 * pow(v, 0.45) - 0.099);
}

static inline float rb_nits_to_pq(float nits) {
  const float m1 = 2610.0 / 16384.0;
  const float m2 = 2523.0 / 4096.0 * 128.0;
  const float c1 = 3424.0 / 4096.0;
  const float c2 = 2413.0 / 4096.0 * 32.0;
  const float c3 = 2392.0 / 4096.0 * 32.0;
  float y = clamp(nits / 10000.0, 0.0, 1.0);
  if (y <= 0.0) return 0.0;
  float ym1 = pow(y, m1);
  return pow((c1 + c2 * ym1) / (1.0 + c3 * ym1), m2);
}

static inline float rb_pq_to_nits(float v) {
  const float m1 = 2610.0 / 16384.0;
  const float m2 = 2523.0 / 4096.0 * 128.0;
  const float c1 = 3424.0 / 4096.0;
  const float c2 = 2413.0 / 4096.0 * 32.0;
  const float c3 = 2392.0 / 4096.0 * 32.0;
  v = clamp(v, 0.0, 1.0);
  if (v <= 0.0) return 0.0;
  float p = pow(v, 1.0 / m2);
  float num = max(p - c1, 0.0);
  float den = max(c2 - c3 * p, 1e-6);
  return 10000.0 * pow(num / den, 1.0 / m1);
}

static inline float rb_hlg_oetf(float e) {
  e = clamp(e, 0.0, 1.0);
  return (e <= (1.0 / 12.0)) ? sqrt(3.0 * e) : (0.17883277 * log(12.0 * e - 0.28466892) + 0.55991073);
}

static inline float rb_hlg_oetf_inverse(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v <= 0.5) ? ((v * v) / 3.0) : ((exp((v - 0.55991073) / 0.17883277) + 0.28466892) / 12.0);
}

static inline float3 rb_hlg_rgb_to_nits(float3 hlg) {
  float3 s = float3(rb_hlg_oetf_inverse(hlg.r), rb_hlg_oetf_inverse(hlg.g), rb_hlg_oetf_inverse(hlg.b));
  float ys = dot(float3(0.2627, 0.6780, 0.0593), s);
  float ootf = (ys > 1e-7) ? (1000.0 * pow(ys, 0.2)) : 0.0;
  return s * ootf;
}

static inline float3 rb_nits_to_hlg_rgb(float3 nits) {
  float3 d = max(nits, float3(0.0)) / 1000.0;
  float yd = dot(float3(0.2627, 0.6780, 0.0593), d);
  if (yd <= 1e-7) return float3(0.0);
  float inv_ootf = pow(yd, -1.0 / 6.0);
  float3 s = d * inv_ootf;
  return float3(rb_hlg_oetf(s.r), rb_hlg_oetf(s.g), rb_hlg_oetf(s.b));
}

static inline float rb_bt2390_tonemap_nits(float nits, float src_peak_nits) {
  const float kSdrWhite = 203.0;
  if (nits <= 0.0) return 0.0;
  float peak = clamp(src_peak_nits, kSdrWhite, 10000.0);
  if (peak <= kSdrWhite + 1.0) return min(nits, kSdrWhite);
  float e_src_max = rb_nits_to_pq(peak);
  float e_dst_max = rb_nits_to_pq(kSdrWhite);
  float e1 = rb_nits_to_pq(nits);
  float e2 = min(e1 / max(e_src_max, 1e-6), 1.0);
  float max_lum = e_dst_max / max(e_src_max, 1e-6);
  float ks = max(0.0, 1.5 * max_lum - 0.5);
  float e3 = e2;
  if (e2 > ks && ks < 1.0) {
    float span = 1.0 - ks;
    float t = clamp((e2 - ks) / span, 0.0, 1.0);
    float t2 = t * t;
    float t3 = t2 * t;
    e3 = (2.0 * t3 - 3.0 * t2 + 1.0) * ks + (t3 - 2.0 * t2 + t) * span +
         (-2.0 * t3 + 3.0 * t2) * max_lum;
  }
  float e4 = min(e3 * e_src_max, e_dst_max);
  return clamp(rb_pq_to_nits(e4), 0.0, kSdrWhite);
}

static inline float rb_dither_tpdf(float2 xy, float inv_levels) {
  float r1 = fract(sin(dot(xy, float2(12.9898, 78.233))) * 43758.5453);
  float r2 = fract(sin(dot(xy + float2(37.2, 17.1), float2(12.9898, 78.233))) * 43758.5453);
  return (r1 - r2) * inv_levels;
}

static inline float rb_acescct_encode_ch(float lin) {
  if (lin <= 0.0078125) {
    return 10.5402377416545 * lin + 0.0729055341958355;
  }
  return (log2(lin) + 9.72) / 17.52;
}

static inline float3 rb_acescct_encode_vec3(float3 c) {
  return float3(rb_acescct_encode_ch(c.r), rb_acescct_encode_ch(c.g), rb_acescct_encode_ch(c.b));
}

static inline float3 rb_encode_rgb(float3 rgb, constant ReadbackUniforms& u,
                                   texture3d<float> color_lut, sampler lut_sampler) {
  if (u.lut_size > 1.0) {
    float3 inp = rgb;
    if (u.lut_shaper != 0u) {
      if (u.src_transfer == 2u) {
        inp = float3(rb_srgb_to_linear(inp.r), rb_srgb_to_linear(inp.g), rb_srgb_to_linear(inp.b));
      } else if (u.src_transfer != 0u) {
        inp = float3(rb_bt709_to_linear(inp.r), rb_bt709_to_linear(inp.g), rb_bt709_to_linear(inp.b));
      }
      inp = rb_acescct_encode_vec3(inp);
    } else {
      inp = (inp - u.lut_domain_min.xyz) * u.lut_domain_inv_span.xyz;
    }
    float3 uvw = (clamp(inp, 0.0, 1.0) * (u.lut_size - 1.0) + 0.5) / u.lut_size;
    return clamp(color_lut.sample(lut_sampler, uvw).rgb, 0.0, 1.0);
  }
  const bool need_linear =
      (u.src_transfer == 0u) || (u.apply_gamut != 0u) || (u.src_transfer != u.dst_transfer);
  if (!need_linear) {
    return clamp(rgb, 0.0, 1.0);
  }
  float3 lin = max(rgb, float3(0.0));
  if (u.src_transfer == 2u) {
    lin = float3(rb_srgb_to_linear(rgb.r), rb_srgb_to_linear(rgb.g), rb_srgb_to_linear(rgb.b));
  } else if (u.src_transfer != 0u) {
    lin = float3(rb_bt709_to_linear(rgb.r), rb_bt709_to_linear(rgb.g), rb_bt709_to_linear(rgb.b));
  }
  if (u.apply_gamut != 0u) {
    lin = float3(dot(u.gamut_row0.xyz, lin),
                 dot(u.gamut_row1.xyz, lin),
                 dot(u.gamut_row2.xyz, lin));
    lin = max(lin, float3(0.0));
  }
  float3 encoded;
  if (u.dst_transfer == 3u) {
    float3 nits = lin * 203.0;
    encoded = float3(rb_nits_to_pq(nits.r), rb_nits_to_pq(nits.g), rb_nits_to_pq(nits.b));
  } else if (u.dst_transfer == 4u) {
    encoded = rb_nits_to_hlg_rgb(lin * 203.0);
  } else if (u.dst_transfer == 0u) {
    encoded = clamp(lin, 0.0, 1.0);
  } else {
    float peak = max(lin.r, max(lin.g, lin.b));
    if (peak > 1.0) {
      float peak_nits = peak * 203.0;
      float mapped = rb_bt2390_tonemap_nits(peak_nits, max(1000.0, peak_nits));
      lin = clamp(lin * (mapped / peak_nits), 0.0, 1.0);
    }
    if (u.dst_transfer == 2u) {
      encoded = float3(rb_linear_to_srgb(lin.r), rb_linear_to_srgb(lin.g), rb_linear_to_srgb(lin.b));
    } else {
      encoded = float3(rb_linear_to_bt709(lin.r), rb_linear_to_bt709(lin.g), rb_linear_to_bt709(lin.b));
    }
  }
  return clamp(encoded, 0.0, 1.0);
}

static inline void rb_composite_subtitle_post_odt(thread float3& v_odt, thread float& v_a,
                                                  float2 xy, constant ReadbackUniforms& u,
                                                  texture2d<float> sub_tex, sampler lut_sampler) {
  if (u.sub_enabled == 0u) return;
  float2 rel = (xy + float2(0.5) - u.sub_rect_px.xy) / max(u.sub_rect_px.zw, float2(1e-5));
  if (rel.x < 0.0 || rel.x > 1.0 || rel.y < 0.0 || rel.y > 1.0) return;
  float4 s = sub_tex.sample(lut_sampler, rel);
  float sa = clamp(s.a, 0.0, 1.0);
  if (sa <= 1e-6) return;

  float3 s_lin709 = float3(rb_srgb_to_linear(s.r), rb_srgb_to_linear(s.g), rb_srgb_to_linear(s.b));
  float3 s_dst = max(float3(dot(u.sub_gamut_row0.xyz, s_lin709),
                            dot(u.sub_gamut_row1.xyz, s_lin709),
                            dot(u.sub_gamut_row2.xyz, s_lin709)),
                     float3(0.0));
  float ref_white = max(u.sub_gamut_row0.w, 0.0);

  float3 v_lin;
  float3 s_lin;
  if (u.dst_transfer == 3u) {
    v_lin = float3(rb_pq_to_nits(v_odt.r), rb_pq_to_nits(v_odt.g), rb_pq_to_nits(v_odt.b));
    s_lin = s_dst * ref_white;
  } else if (u.dst_transfer == 4u) {
    v_lin = rb_hlg_rgb_to_nits(v_odt);
    s_lin = s_dst * min(ref_white, 1000.0);
  } else if (u.dst_transfer == 0u) {
    v_lin = clamp(v_odt, 0.0, 1.0);
    s_lin = s_dst;
  } else if (u.dst_transfer == 2u) {
    v_lin = float3(rb_srgb_to_linear(v_odt.r), rb_srgb_to_linear(v_odt.g), rb_srgb_to_linear(v_odt.b));
    s_lin = s_dst;
  } else {
    v_lin = float3(rb_bt709_to_linear(v_odt.r), rb_bt709_to_linear(v_odt.g), rb_bt709_to_linear(v_odt.b));
    s_lin = s_dst;
  }

  float3 blended;
  if (u.unpremultiply != 0u) {
    float out_a = sa + v_a * (1.0 - sa);
    blended = (out_a > 1e-5) ? ((s_lin * sa + v_lin * v_a * (1.0 - sa)) / out_a) : float3(0.0);
    v_a = out_a;
  } else {
    blended = s_lin * sa + v_lin * (1.0 - sa);
  }

  if (u.dst_transfer == 3u) {
    v_odt = float3(rb_nits_to_pq(blended.r), rb_nits_to_pq(blended.g), rb_nits_to_pq(blended.b));
  } else if (u.dst_transfer == 4u) {
    v_odt = rb_nits_to_hlg_rgb(blended);
  } else if (u.dst_transfer == 0u) {
    v_odt = clamp(blended, 0.0, 1.0);
  } else if (u.dst_transfer == 2u) {
    v_odt = float3(rb_linear_to_srgb(blended.r), rb_linear_to_srgb(blended.g), rb_linear_to_srgb(blended.b));
  } else {
    v_odt = float3(rb_linear_to_bt709(blended.r), rb_linear_to_bt709(blended.g), rb_linear_to_bt709(blended.b));
  }
}

static inline float3 rb_finalize_rgb(float3 raw_rgb, thread float& v_a, float2 xy,
                                     constant ReadbackUniforms& u, float dither_inv_levels,
                                     texture3d<float> color_lut, texture2d<float> sub_tex,
                                     sampler lut_sampler) {
  float3 encoded = rb_encode_rgb(raw_rgb, u, color_lut, lut_sampler);
  rb_composite_subtitle_post_odt(encoded, v_a, xy, u, sub_tex, lut_sampler);
  if (dither_inv_levels > 0.0) {
    encoded = clamp(encoded + float3(rb_dither_tpdf(xy, dither_inv_levels)), 0.0, 1.0);
  } else {
    encoded = clamp(encoded, 0.0, 1.0);
  }
  return encoded;
}

kernel void mf_readback_to_u8(texture2d<float, access::read> src [[texture(0)]],
                              texture3d<float> color_lut [[texture(3)]],
                              texture2d<float> sub_tex [[texture(4)]],
                              sampler lut_sampler [[sampler(0)]],
                              device uchar4* dst [[buffer(0)]],
                              constant ReadbackUniforms& u [[buffer(1)]],
                              uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= u.width || gid.y >= u.height) {
    return;
  }
  float4 c = src.read(gid);
  float a = clamp(c.a, 0.0, 1.0);
  float3 raw_rgb = c.rgb;
  if (u.unpremultiply != 0u) {
    raw_rgb = (a > 1e-5) ? (raw_rgb / a) : float3(0.0);
  }
  float3 rgb = rb_finalize_rgb(raw_rgb, a, float2(gid), u, 1.0 / 255.0, color_lut, sub_tex, lut_sampler);
  uchar4 px;
  if (u.dst_bgra != 0u) {
    px = uchar4(uchar(round(rgb.b * 255.0)),
                uchar(round(rgb.g * 255.0)),
                uchar(round(rgb.r * 255.0)),
                uchar(round(a * 255.0)));
  } else {
    px = uchar4(uchar(round(rgb.r * 255.0)),
                uchar(round(rgb.g * 255.0)),
                uchar(round(rgb.b * 255.0)),
                uchar(round(a * 255.0)));
  }
  dst[gid.y * u.width + gid.x] = px;
}

static inline float3 rb_fetch_and_finalize(texture2d<float, access::read> src, uint2 coord,
                                           constant ReadbackUniforms& u, float dither_inv_levels,
                                           texture3d<float> color_lut, texture2d<float> sub_tex,
                                           sampler lut_sampler) {
  float4 s = src.read(coord);
  float a = clamp(s.a, 0.0, 1.0);
  float3 rgb = (u.unpremultiply != 0u) ? ((a > 1e-5) ? (s.rgb / a) : float3(0.0)) : s.rgb;
  return rb_finalize_rgb(rgb, a, float2(coord), u, dither_inv_levels, color_lut, sub_tex, lut_sampler);
}

kernel void mf_readback_to_nv12(texture2d<float, access::read> src [[texture(0)]],
                                texture3d<float> color_lut [[texture(3)]],
                                texture2d<float> sub_tex [[texture(4)]],
                                sampler lut_sampler [[sampler(0)]],
                                device uchar* y_out [[buffer(0)]],
                                device uchar2* uv_out [[buffer(1)]],
                                constant ReadbackUniforms& u [[buffer(2)]],
                                uint2 gid [[thread_position_in_grid]]) {
  uint cw = (u.width + 1u) / 2u;
  uint ch = (u.height + 1u) / 2u;
  if (gid.x >= cw || gid.y >= ch) {
    return;
  }
  uint x0 = gid.x * 2u;
  uint y0 = gid.y * 2u;
  uint x1 = min(x0 + 1u, u.width - 1u);
  uint y1 = min(y0 + 1u, u.height - 1u);

  float3 c00 = rb_fetch_and_finalize(src, uint2(x0, y0), u, 1.0 / 255.0, color_lut, sub_tex, lut_sampler);
  float3 c10 = rb_fetch_and_finalize(src, uint2(x1, y0), u, 1.0 / 255.0, color_lut, sub_tex, lut_sampler);
  float3 c01 = rb_fetch_and_finalize(src, uint2(x0, y1), u, 1.0 / 255.0, color_lut, sub_tex, lut_sampler);
  float3 c11 = rb_fetch_and_finalize(src, uint2(x1, y1), u, 1.0 / 255.0, color_lut, sub_tex, lut_sampler);

  float y00 = u.y_offset + u.y_scale * (u.kr * c00.r + u.kg * c00.g + u.kb * c00.b);
  float y10 = u.y_offset + u.y_scale * (u.kr * c10.r + u.kg * c10.g + u.kb * c10.b);
  float y01 = u.y_offset + u.y_scale * (u.kr * c01.r + u.kg * c01.g + u.kb * c01.b);
  float y11 = u.y_offset + u.y_scale * (u.kr * c11.r + u.kg * c11.g + u.kb * c11.b);

  y_out[y0 * u.width + x0] = uchar(round(clamp(y00, 0.0, 1.0) * 255.0));
  if (x0 + 1u < u.width) {
    y_out[y0 * u.width + (x0 + 1u)] = uchar(round(clamp(y10, 0.0, 1.0) * 255.0));
  }
  if (y0 + 1u < u.height) {
    y_out[(y0 + 1u) * u.width + x0] = uchar(round(clamp(y01, 0.0, 1.0) * 255.0));
    if (x0 + 1u < u.width) {
      y_out[(y0 + 1u) * u.width + (x0 + 1u)] = uchar(round(clamp(y11, 0.0, 1.0) * 255.0));
    }
  }

  float3 avg = 0.25 * (c00 + c10 + c01 + c11);
  float luma = u.kr * avg.r + u.kg * avg.g + u.kb * avg.b;
  float cb = u.uv_offset + u.uv_scale * ((avg.b - luma) / (2.0 * (1.0 - u.kb)));
  float cr = u.uv_offset + u.uv_scale * ((avg.r - luma) / (2.0 * (1.0 - u.kr)));
  uv_out[gid.y * cw + gid.x] = uchar2(uchar(round(clamp(cb, 0.0, 1.0) * 255.0)),
                                      uchar(round(clamp(cr, 0.0, 1.0) * 255.0)));
}

kernel void mf_readback_to_p010(texture2d<float, access::read> src [[texture(0)]],
                                texture3d<float> color_lut [[texture(3)]],
                                texture2d<float> sub_tex [[texture(4)]],
                                sampler lut_sampler [[sampler(0)]],
                                device ushort* y_out [[buffer(0)]],
                                device ushort2* uv_out [[buffer(1)]],
                                constant ReadbackUniforms& u [[buffer(2)]],
                                uint2 gid [[thread_position_in_grid]]) {
  uint cw = (u.width + 1u) / 2u;
  uint ch = (u.height + 1u) / 2u;
  if (gid.x >= cw || gid.y >= ch) {
    return;
  }
  uint x0 = gid.x * 2u;
  uint y0 = gid.y * 2u;
  uint x1 = min(x0 + 1u, u.width - 1u);
  uint y1 = min(y0 + 1u, u.height - 1u);

  float3 c00 = rb_fetch_and_finalize(src, uint2(x0, y0), u, 1.0 / 1023.0, color_lut, sub_tex, lut_sampler);
  float3 c10 = rb_fetch_and_finalize(src, uint2(x1, y0), u, 1.0 / 1023.0, color_lut, sub_tex, lut_sampler);
  float3 c01 = rb_fetch_and_finalize(src, uint2(x0, y1), u, 1.0 / 1023.0, color_lut, sub_tex, lut_sampler);
  float3 c11 = rb_fetch_and_finalize(src, uint2(x1, y1), u, 1.0 / 1023.0, color_lut, sub_tex, lut_sampler);

  float y00 = u.y_offset + u.y_scale * (u.kr * c00.r + u.kg * c00.g + u.kb * c00.b);
  float y10 = u.y_offset + u.y_scale * (u.kr * c10.r + u.kg * c10.g + u.kb * c10.b);
  float y01 = u.y_offset + u.y_scale * (u.kr * c01.r + u.kg * c01.g + u.kb * c01.b);
  float y11 = u.y_offset + u.y_scale * (u.kr * c11.r + u.kg * c11.g + u.kb * c11.b);

  y_out[y0 * u.width + x0] = ushort(round(clamp(y00, 0.0, 1.0) * 1023.0)) << 6u;
  if (x0 + 1u < u.width) {
    y_out[y0 * u.width + (x0 + 1u)] = ushort(round(clamp(y10, 0.0, 1.0) * 1023.0)) << 6u;
  }
  if (y0 + 1u < u.height) {
    y_out[(y0 + 1u) * u.width + x0] = ushort(round(clamp(y01, 0.0, 1.0) * 1023.0)) << 6u;
    if (x0 + 1u < u.width) {
      y_out[(y0 + 1u) * u.width + (x0 + 1u)] = ushort(round(clamp(y11, 0.0, 1.0) * 1023.0)) << 6u;
    }
  }

  float3 avg = 0.25 * (c00 + c10 + c01 + c11);
  float luma = u.kr * avg.r + u.kg * avg.g + u.kb * avg.b;
  float cb = u.uv_offset + u.uv_scale * ((avg.b - luma) / (2.0 * (1.0 - u.kb)));
  float cr = u.uv_offset + u.uv_scale * ((avg.r - luma) / (2.0 * (1.0 - u.kr)));
  uv_out[gid.y * cw + gid.x] = ushort2(ushort(round(clamp(cb, 0.0, 1.0) * 1023.0)) << 6u,
                                       ushort(round(clamp(cr, 0.0, 1.0) * 1023.0)) << 6u);
}

kernel void mf_export_to_nv12_tex(texture2d<float, access::read> src [[texture(0)]],
                                  texture2d<float, access::write> y_tex [[texture(1)]],
                                  texture2d<float, access::write> uv_tex [[texture(2)]],
                                  texture3d<float> color_lut [[texture(3)]],
                                  texture2d<float> sub_tex [[texture(4)]],
                                  sampler lut_sampler [[sampler(0)]],
                                  constant ReadbackUniforms& u [[buffer(0)]],
                                  uint2 gid [[thread_position_in_grid]]) {
  uint cw = (u.width + 1u) / 2u;
  uint ch = (u.height + 1u) / 2u;
  if (gid.x >= cw || gid.y >= ch) {
    return;
  }
  uint x0 = gid.x * 2u;
  uint y0 = gid.y * 2u;
  uint x1 = min(x0 + 1u, u.width - 1u);
  uint y1 = min(y0 + 1u, u.height - 1u);

  float3 c00 = rb_fetch_and_finalize(src, uint2(x0, y0), u, 1.0 / 255.0, color_lut, sub_tex, lut_sampler);
  float3 c10 = rb_fetch_and_finalize(src, uint2(x1, y0), u, 1.0 / 255.0, color_lut, sub_tex, lut_sampler);
  float3 c01 = rb_fetch_and_finalize(src, uint2(x0, y1), u, 1.0 / 255.0, color_lut, sub_tex, lut_sampler);
  float3 c11 = rb_fetch_and_finalize(src, uint2(x1, y1), u, 1.0 / 255.0, color_lut, sub_tex, lut_sampler);

  float y00 = clamp(u.y_offset + u.y_scale * (u.kr * c00.r + u.kg * c00.g + u.kb * c00.b), 0.0, 1.0);
  float y10 = clamp(u.y_offset + u.y_scale * (u.kr * c10.r + u.kg * c10.g + u.kb * c10.b), 0.0, 1.0);
  float y01 = clamp(u.y_offset + u.y_scale * (u.kr * c01.r + u.kg * c01.g + u.kb * c01.b), 0.0, 1.0);
  float y11 = clamp(u.y_offset + u.y_scale * (u.kr * c11.r + u.kg * c11.g + u.kb * c11.b), 0.0, 1.0);

  y_tex.write(float4(y00, 0.0, 0.0, 1.0), uint2(x0, y0));
  if (x0 + 1u < u.width) y_tex.write(float4(y10, 0.0, 0.0, 1.0), uint2(x0 + 1u, y0));
  if (y0 + 1u < u.height) {
    y_tex.write(float4(y01, 0.0, 0.0, 1.0), uint2(x0, y0 + 1u));
    if (x0 + 1u < u.width) y_tex.write(float4(y11, 0.0, 0.0, 1.0), uint2(x0 + 1u, y0 + 1u));
  }

  float3 avg = 0.25 * (c00 + c10 + c01 + c11);
  float luma = u.kr * avg.r + u.kg * avg.g + u.kb * avg.b;
  float cb = clamp(u.uv_offset + u.uv_scale * ((avg.b - luma) / (2.0 * (1.0 - u.kb))), 0.0, 1.0);
  float cr = clamp(u.uv_offset + u.uv_scale * ((avg.r - luma) / (2.0 * (1.0 - u.kr))), 0.0, 1.0);
  uv_tex.write(float4(cb, cr, 0.0, 1.0), gid);
}

static inline float rb_pack_p010_unorm(float v) {
  float q10 = round(clamp(v, 0.0, 1.0) * 1023.0);
  return (q10 * 64.0) / 65535.0;
}

kernel void mf_export_to_p010_tex(texture2d<float, access::read> src [[texture(0)]],
                                  texture2d<float, access::write> y_tex [[texture(1)]],
                                  texture2d<float, access::write> uv_tex [[texture(2)]],
                                  texture3d<float> color_lut [[texture(3)]],
                                  texture2d<float> sub_tex [[texture(4)]],
                                  sampler lut_sampler [[sampler(0)]],
                                  constant ReadbackUniforms& u [[buffer(0)]],
                                  uint2 gid [[thread_position_in_grid]]) {
  uint cw = (u.width + 1u) / 2u;
  uint ch = (u.height + 1u) / 2u;
  if (gid.x >= cw || gid.y >= ch) {
    return;
  }
  uint x0 = gid.x * 2u;
  uint y0 = gid.y * 2u;
  uint x1 = min(x0 + 1u, u.width - 1u);
  uint y1 = min(y0 + 1u, u.height - 1u);

  float3 c00 = rb_fetch_and_finalize(src, uint2(x0, y0), u, 1.0 / 1023.0, color_lut, sub_tex, lut_sampler);
  float3 c10 = rb_fetch_and_finalize(src, uint2(x1, y0), u, 1.0 / 1023.0, color_lut, sub_tex, lut_sampler);
  float3 c01 = rb_fetch_and_finalize(src, uint2(x0, y1), u, 1.0 / 1023.0, color_lut, sub_tex, lut_sampler);
  float3 c11 = rb_fetch_and_finalize(src, uint2(x1, y1), u, 1.0 / 1023.0, color_lut, sub_tex, lut_sampler);

  float y00 = u.y_offset + u.y_scale * (u.kr * c00.r + u.kg * c00.g + u.kb * c00.b);
  float y10 = u.y_offset + u.y_scale * (u.kr * c10.r + u.kg * c10.g + u.kb * c10.b);
  float y01 = u.y_offset + u.y_scale * (u.kr * c01.r + u.kg * c01.g + u.kb * c01.b);
  float y11 = u.y_offset + u.y_scale * (u.kr * c11.r + u.kg * c11.g + u.kb * c11.b);

  y_tex.write(float4(rb_pack_p010_unorm(y00), 0.0, 0.0, 1.0), uint2(x0, y0));
  if (x0 + 1u < u.width) y_tex.write(float4(rb_pack_p010_unorm(y10), 0.0, 0.0, 1.0), uint2(x0 + 1u, y0));
  if (y0 + 1u < u.height) {
    y_tex.write(float4(rb_pack_p010_unorm(y01), 0.0, 0.0, 1.0), uint2(x0, y0 + 1u));
    if (x0 + 1u < u.width) {
      y_tex.write(float4(rb_pack_p010_unorm(y11), 0.0, 0.0, 1.0), uint2(x0 + 1u, y0 + 1u));
    }
  }

  float3 avg = 0.25 * (c00 + c10 + c01 + c11);
  float luma = u.kr * avg.r + u.kg * avg.g + u.kb * avg.b;
  float cb = u.uv_offset + u.uv_scale * ((avg.b - luma) / (2.0 * (1.0 - u.kb)));
  float cr = u.uv_offset + u.uv_scale * ((avg.r - luma) / (2.0 * (1.0 - u.kr)));
  uv_tex.write(float4(rb_pack_p010_unorm(cb), rb_pack_p010_unorm(cr), 0.0, 1.0), gid);
}

kernel void mf_export_to_p210_tex(texture2d<float, access::read> src [[texture(0)]],
                                  texture2d<float, access::write> y_tex [[texture(1)]],
                                  texture2d<float, access::write> uv_tex [[texture(2)]],
                                  texture3d<float> color_lut [[texture(3)]],
                                  texture2d<float> sub_tex [[texture(4)]],
                                  sampler lut_sampler [[sampler(0)]],
                                  constant ReadbackUniforms& u [[buffer(0)]],
                                  uint2 gid [[thread_position_in_grid]]) {
  uint cw = (u.width + 1u) / 2u;
  if (gid.x >= cw || gid.y >= u.height) {
    return;
  }
  uint x0 = gid.x * 2u;
  uint x1 = min(x0 + 1u, u.width - 1u);
  uint y0 = gid.y;

  float3 c0 = rb_fetch_and_finalize(src, uint2(x0, y0), u, 1.0 / 1023.0, color_lut, sub_tex, lut_sampler);
  float3 c1 = rb_fetch_and_finalize(src, uint2(x1, y0), u, 1.0 / 1023.0, color_lut, sub_tex, lut_sampler);

  float yv0 = u.y_offset + u.y_scale * (u.kr * c0.r + u.kg * c0.g + u.kb * c0.b);
  float yv1 = u.y_offset + u.y_scale * (u.kr * c1.r + u.kg * c1.g + u.kb * c1.b);
  y_tex.write(float4(rb_pack_p010_unorm(yv0), 0.0, 0.0, 1.0), uint2(x0, y0));
  if (x0 + 1u < u.width) y_tex.write(float4(rb_pack_p010_unorm(yv1), 0.0, 0.0, 1.0), uint2(x0 + 1u, y0));

  float3 avg = 0.5 * (c0 + c1);
  float luma = u.kr * avg.r + u.kg * avg.g + u.kb * avg.b;
  float cb = u.uv_offset + u.uv_scale * ((avg.b - luma) / (2.0 * (1.0 - u.kb)));
  float cr = u.uv_offset + u.uv_scale * ((avg.r - luma) / (2.0 * (1.0 - u.kr)));
  uv_tex.write(float4(rb_pack_p010_unorm(cb), rb_pack_p010_unorm(cr), 0.0, 1.0), gid);
}
)MSL";

}  // namespace yacut::platform::apple
