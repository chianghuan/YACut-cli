#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0) uniform sampler2D tex;
layout(set = 0, binding = 1) uniform sampler3D display_lut;
layout(set = 0, binding = 2) uniform sampler3D odt_lut;
layout(set = 0, binding = 3) uniform sampler2D sub_tex;

layout(push_constant) uniform PresentPC {
  vec4 rect_norm;
  uint apply_gamut;  // 0 = 直通, 1 = 3x3 线性光矩阵, 2 = 完整 ICC/EDID 3D LUT
  uint is_overlay;
  float lut_size;
  uint color_flags;  // bit0: src_is_linear(rgba16f); bits1..2: dst_mode (0=SDR, 1=HDR10_PQ, 2=scRGB); bit3: odt_shaper; bit4: sub_enabled
  vec4 gamut_row0;
  vec4 gamut_row1;
  vec4 gamut_row2;
  vec4 odt_domain_min;      // xyz = domain_min, w = odt_lut_size (>1.0 启用 ODT 3D LUT)
  vec4 odt_domain_inv_span; // xyz = 1 / (domain_max - domain_min), w = sub_ref_white_nits
  vec4 sub_rect_uv;         // (u0, v0, du, dv) in video UV [0, 1] space
} pc;

float srgb_to_linear_ch(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v <= 0.04045) ? (v / 12.92) : pow((v + 0.055) / 1.055, 2.4);
}

float linear_to_srgb_ch(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v <= 0.0031308) ? (v * 12.92) : (1.055 * pow(v, 1.0 / 2.4) - 0.055);
}

float nits_to_pq(float nits) {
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

float pq_to_nits(float v) {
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

float bt2390_tonemap_nits(float nits, float src_peak_nits) {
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

// 零均值三角分布抖动（Triangular PDF Dithering），消除 8-bit/10-bit 色彩转换后的暗部色带。
float dither_tpdf(vec2 frag_xy, float inv_levels) {
  float r1 = fract(sin(dot(frag_xy, vec2(12.9898, 78.233))) * 43758.5453);
  float r2 = fract(sin(dot(frag_xy + vec2(37.2, 17.1), vec2(12.9898, 78.233))) * 43758.5453);
  return (r1 - r2) * inv_levels;
}

vec3 srgb_to_linear_vec3(vec3 c) {
  return vec3(srgb_to_linear_ch(c.r), srgb_to_linear_ch(c.g), srgb_to_linear_ch(c.b));
}

float acescct_encode_ch(float lin) {
  if (lin <= 0.0078125) {
    return 10.5402377416545 * lin + 0.0729055341958355;
  }
  return (log2(lin) + 9.72) / 17.52;
}

vec3 acescct_encode_vec3(vec3 c) {
  return vec3(acescct_encode_ch(c.r), acescct_encode_ch(c.g), acescct_encode_ch(c.b));
}

// Post-ODT 字幕显示光线性混合（视频 ODT 之后、Windows ICC display_lut 与 TPDF 抖动之前）。
vec3 composite_subtitle_present(vec3 v_odt, uint dst_mode, vec2 uv) {
  if (((pc.color_flags >> 4u) & 1u) == 0u) return v_odt;
  vec2 rel = (uv - pc.sub_rect_uv.xy) / max(pc.sub_rect_uv.zw, vec2(1e-5));
  if (rel.x < 0.0 || rel.x > 1.0 || rel.y < 0.0 || rel.y > 1.0) return v_odt;
  vec4 s = texture(sub_tex, rel);
  float sa = clamp(s.a, 0.0, 1.0);
  if (sa <= 1e-6) return v_odt;
  vec3 s_lin709 = srgb_to_linear_vec3(s.rgb);
  float ref_white = max(pc.odt_domain_inv_span.w, 0.0);
  if (dst_mode == 1u) {
    vec3 s_2020 = max(vec3(
        0.6274040 * s_lin709.r + 0.3292820 * s_lin709.g + 0.0433136 * s_lin709.b,
        0.0690970 * s_lin709.r + 0.9195400 * s_lin709.g + 0.0113612 * s_lin709.b,
        0.0163916 * s_lin709.r + 0.0880132 * s_lin709.g + 0.8955950 * s_lin709.b), vec3(0.0));
    vec3 v_nits = vec3(pq_to_nits(v_odt.r), pq_to_nits(v_odt.g), pq_to_nits(v_odt.b));
    vec3 out_nits = (s_2020 * ref_white) * sa + v_nits * (1.0 - sa);
    return vec3(nits_to_pq(out_nits.r), nits_to_pq(out_nits.g), nits_to_pq(out_nits.b));
  }
  if (dst_mode == 2u) {
    vec3 s_scrgb = s_lin709 * (ref_white / 80.0);
    return s_scrgb * sa + v_odt * (1.0 - sa);
  }
  vec3 v_lin = srgb_to_linear_vec3(v_odt);
  vec3 out_lin = clamp(s_lin709 * sa + v_lin * (1.0 - sa), 0.0, 1.0);
  return vec3(linear_to_srgb_ch(out_lin.r), linear_to_srgb_ch(out_lin.g), linear_to_srgb_ch(out_lin.b));
}

void main() {
  const uint src_is_linear = pc.color_flags & 1u;
  const uint dst_mode = (pc.color_flags >> 1u) & 3u;
  vec4 c = texture(tex, v_uv);

  if (pc.is_overlay != 0u) {
    if (dst_mode == 1u) {
      // UI 叠层（sRGB BGRA8）→ 线性 BT.709 → BT.2020 → 203 nits ST.2084 PQ
      vec3 lin709 = srgb_to_linear_vec3(c.rgb);
      vec3 lin2020 = vec3(
          0.6274040 * lin709.r + 0.3292820 * lin709.g + 0.0433136 * lin709.b,
          0.0690970 * lin709.r + 0.9195400 * lin709.g + 0.0113612 * lin709.b,
          0.0163916 * lin709.r + 0.0880132 * lin709.g + 0.8955950 * lin709.b);
      vec3 nits = max(lin2020, vec3(0.0)) * 203.0;
      out_color = vec4(nits_to_pq(nits.r), nits_to_pq(nits.g), nits_to_pq(nits.b), c.a);
      return;
    }
    if (dst_mode == 2u) {
      // UI 叠层（sRGB BGRA8）→ scRGB 线性光（1.0 == 80 nits，故 SDR 白 203 nits = 2.5375）
      vec3 lin = srgb_to_linear_vec3(c.rgb) * (203.0 / 80.0);
      out_color = vec4(lin, c.a);
      return;
    }
    out_color = c;
    return;
  }

  vec3 rgb = c.rgb;

  // 路径 A：显式 ODT 3D LUT（如 ACES 2.0 Display View / 全局 .cube LUT）→ 级联可选 ICC display_lut
  const float odt_lut_size = pc.odt_domain_min.w;
  if (odt_lut_size > 1.0) {
    const uint odt_shaper = (pc.color_flags >> 3u) & 1u;
    vec3 inp = rgb;
    if (odt_shaper != 0u) {
      if (src_is_linear == 0u) {
        inp = srgb_to_linear_vec3(inp);
      }
      inp = acescct_encode_vec3(inp);
    } else {
      inp = (inp - pc.odt_domain_min.xyz) * pc.odt_domain_inv_span.xyz;
    }
    vec3 uvw = (clamp(inp, 0.0, 1.0) * (odt_lut_size - 1.0) + 0.5) / odt_lut_size;
    vec3 mapped = texture(odt_lut, uvw).rgb;

    if (dst_mode == 1u) {
      vec3 pq = composite_subtitle_present(clamp(mapped, 0.0, 1.0), 1u, v_uv);
      pq = clamp(pq + vec3(dither_tpdf(gl_FragCoord.xy, 1.0 / 1023.0)), 0.0, 1.0);
      out_color = vec4(pq, 1.0);
      return;
    }
    if (dst_mode == 2u) {
      vec3 sc = composite_subtitle_present(mapped * (203.0 / 80.0), 2u, v_uv);
      out_color = vec4(sc, 1.0);
      return;
    }

    mapped = composite_subtitle_present(clamp(mapped, 0.0, 1.0), 0u, v_uv);
    if (pc.apply_gamut == 2u && pc.lut_size > 1.0) {
      vec3 duvw = (mapped * (pc.lut_size - 1.0) + 0.5) / pc.lut_size;
      mapped = clamp(texture(display_lut, duvw).rgb, 0.0, 1.0);
    } else if (pc.apply_gamut == 1u) {
      vec3 dlin = srgb_to_linear_vec3(mapped);
      dlin = clamp(vec3(dot(pc.gamut_row0.xyz, dlin),
                        dot(pc.gamut_row1.xyz, dlin),
                        dot(pc.gamut_row2.xyz, dlin)),
                   0.0, 1.0);
      mapped = vec3(linear_to_srgb_ch(dlin.r),
                    linear_to_srgb_ch(dlin.g),
                    linear_to_srgb_ch(dlin.b));
    }
    mapped = clamp(mapped + vec3(dither_tpdf(gl_FragCoord.xy, 1.0 / 255.0)), 0.0, 1.0);
    out_color = vec4(mapped, 1.0);
    return;
  }

  // 路径 1：HDR10 ST.2084 PQ 直通（A2B10G10R10_UNORM + VK_COLOR_SPACE_HDR10_ST2084_EXT）
  if (dst_mode == 1u) {
    vec3 lin = (src_is_linear != 0u) ? max(rgb, vec3(0.0)) : srgb_to_linear_vec3(rgb);
    if (pc.apply_gamut == 1u) {
      lin = vec3(dot(pc.gamut_row0.xyz, lin),
                 dot(pc.gamut_row1.xyz, lin),
                 dot(pc.gamut_row2.xyz, lin));
      lin = max(lin, vec3(0.0));
    }
    vec3 nits = lin * 203.0;
    vec3 pq = vec3(nits_to_pq(nits.r), nits_to_pq(nits.g), nits_to_pq(nits.b));
    pq = composite_subtitle_present(pq, 1u, v_uv);
    pq = clamp(pq + vec3(dither_tpdf(gl_FragCoord.xy, 1.0 / 1023.0)), 0.0, 1.0);
    out_color = vec4(pq, 1.0);
    return;
  }

  // 路径 2：Extended Linear scRGB 直通（R16G16B16A16_SFLOAT + EXTENDED_SRGB_LINEAR_EXT）
  if (dst_mode == 2u) {
    vec3 lin = (src_is_linear != 0u) ? max(rgb, vec3(0.0)) : srgb_to_linear_vec3(rgb);
    if (pc.apply_gamut == 1u) {
      // scRGB 允许负通道以无损表达 BT.2020/P3 广色域，不强行截断至 >=0。
      lin = vec3(dot(pc.gamut_row0.xyz, lin),
                 dot(pc.gamut_row1.xyz, lin),
                 dot(pc.gamut_row2.xyz, lin));
    }
    vec3 sc = composite_subtitle_present(lin * (203.0 / 80.0), 2u, v_uv);
    out_color = vec4(sc, 1.0);
    return;
  }

  // 路径 0：标准 SDR sRGB SwapChain（含超 1.0 HDR 高光的 BT.2390 软滚降）
  if (pc.apply_gamut == 1u) {
    vec3 lin = (src_is_linear != 0u) ? max(rgb, vec3(0.0)) : srgb_to_linear_vec3(rgb);
    vec3 mapped = vec3(dot(pc.gamut_row0.xyz, lin),
                       dot(pc.gamut_row1.xyz, lin),
                       dot(pc.gamut_row2.xyz, lin));
    mapped = max(mapped, vec3(0.0));
    float peak = max(mapped.r, max(mapped.g, mapped.b));
    if (peak > 1.0) {
      float peak_nits = peak * 203.0;
      float tm = bt2390_tonemap_nits(peak_nits, max(1000.0, peak_nits));
      mapped = clamp(mapped * (tm / peak_nits), 0.0, 1.0);
    } else {
      mapped = clamp(mapped, 0.0, 1.0);
    }
    rgb = vec3(linear_to_srgb_ch(mapped.r),
               linear_to_srgb_ch(mapped.g),
               linear_to_srgb_ch(mapped.b));
    rgb = composite_subtitle_present(rgb, 0u, v_uv);
  } else {
    if (src_is_linear != 0u) {
      vec3 lin = max(rgb, vec3(0.0));
      float peak = max(lin.r, max(lin.g, lin.b));
      if (peak > 1.0) {
        float peak_nits = peak * 203.0;
        float tm = bt2390_tonemap_nits(peak_nits, max(1000.0, peak_nits));
        lin = clamp(lin * (tm / peak_nits), 0.0, 1.0);
      }
      rgb = vec3(linear_to_srgb_ch(lin.r), linear_to_srgb_ch(lin.g), linear_to_srgb_ch(lin.b));
    } else {
      rgb = clamp(rgb, 0.0, 1.0);
    }
    rgb = composite_subtitle_present(rgb, 0u, v_uv);
    if (pc.apply_gamut == 2u && pc.lut_size > 1.0) {
      vec3 uvw = (rgb * (pc.lut_size - 1.0) + 0.5) / pc.lut_size;
      rgb = clamp(texture(display_lut, uvw).rgb, 0.0, 1.0);
    }
  }
  rgb = clamp(rgb + vec3(dither_tpdf(gl_FragCoord.xy, 1.0 / 255.0)), 0.0, 1.0);
  out_color = vec4(rgb, 1.0);
}
