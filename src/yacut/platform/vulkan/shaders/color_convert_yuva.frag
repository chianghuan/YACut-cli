#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0) uniform sampler2D tex_y;
layout(set = 0, binding = 1) uniform sampler2D tex_u;
layout(set = 0, binding = 2) uniform sampler2D tex_v;
layout(set = 0, binding = 3) uniform sampler2D tex_a;
layout(set = 0, binding = 4) uniform sampler3D color_lut;

layout(push_constant) uniform ColorConvertPC {
  float y_offset;
  float y_scale;
  float r_v;
  float g_u;
  float g_v;
  float b_u;
  float chroma_scale;
  uint flags;
  vec4 gamut_row0;
  vec4 gamut_row1;
  vec4 gamut_row2;
  float sample_scale;
  float chroma_zero;
  float hdr_peak_nits;
  float lut_size;
} pc;

vec2 apply_orientation_uv(vec2 uv) {
  uint rot = pc.flags & 3u;
  vec2 src = uv;
  if (rot == 1u) {
    src = vec2(uv.y, 1.0 - uv.x);
  } else if (rot == 2u) {
    src = vec2(1.0 - uv.x, 1.0 - uv.y);
  } else if (rot == 3u) {
    src = vec2(1.0 - uv.y, uv.x);
  }
  if ((pc.flags & 4u) != 0u) {
    src.x = 1.0 - src.x;
  }
  return src;
}

float srgb_to_linear_ch(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v <= 0.04045) ? (v / 12.92) : pow((v + 0.055) / 1.055, 2.4);
}

float linear_to_srgb_ch(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v <= 0.0031308) ? (v * 12.92) : (1.055 * pow(v, 1.0 / 2.4) - 0.055);
}

float bt709_to_linear_ch(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v < 0.081) ? (v / 4.5) : pow((v + 0.099) / 1.099, 1.0 / 0.45);
}

float linear_to_bt709_ch(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v < 0.018) ? (v * 4.5) : (1.099 * pow(v, 0.45) - 0.099);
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

float hlg_oetf_inv(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v <= 0.5) ? (v * v / 3.0) : ((exp((v - 0.55991073) / 0.17883277) + 0.28466892) / 12.0);
}

vec3 hlg_rgb_to_nits(vec3 c) {
  vec3 s = vec3(hlg_oetf_inv(c.r), hlg_oetf_inv(c.g), hlg_oetf_inv(c.b));
  float ys = dot(vec3(0.2627, 0.6780, 0.0593), s);
  float ootf = (ys > 1e-7) ? (1000.0 * pow(ys, 0.2)) : 0.0;
  return s * ootf;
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

vec3 hdr_to_sdr_linear_rgb(vec3 rgb, uint src_tf, float peak_nits) {
  vec3 nits = (src_tf == 3u)
                  ? vec3(pq_to_nits(rgb.r), pq_to_nits(rgb.g), pq_to_nits(rgb.b))
                  : hlg_rgb_to_nits(rgb);
  float peak_ch = max(nits.r, max(nits.g, nits.b));
  if (peak_ch <= 1e-6) return vec3(0.0);
  float mapped = bt2390_tonemap_nits(peak_ch, peak_nits);
  float scale = (mapped / peak_ch) / 203.0;
  return clamp(nits * scale, 0.0, 1.0);
}

vec3 gamut_clip_preserve_luma(vec3 lin) {
  float min_c = min(lin.r, min(lin.g, lin.b));
  if (min_c < 0.0) {
    float luma = max(dot(vec3(0.2126, 0.7152, 0.0722), lin), 0.0);
    if (luma <= 1e-6) return vec3(0.0);
    float t = luma / (luma - min_c);
    lin = mix(vec3(luma), lin, t);
  }
  return clamp(lin, 0.0, 1.0);
}

vec3 to_linear_rgb(vec3 c, uint code) {
  if (code == 0u) return c;
  if (code == 2u) return vec3(srgb_to_linear_ch(c.r), srgb_to_linear_ch(c.g), srgb_to_linear_ch(c.b));
  return vec3(bt709_to_linear_ch(c.r), bt709_to_linear_ch(c.g), bt709_to_linear_ch(c.b));
}

vec3 from_linear_rgb(vec3 c, uint code) {
  if (code == 0u) return c;
  if (code == 2u) return vec3(linear_to_srgb_ch(c.r), linear_to_srgb_ch(c.g), linear_to_srgb_ch(c.b));
  return vec3(linear_to_bt709_ch(c.r), linear_to_bt709_ch(c.g), linear_to_bt709_ch(c.b));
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

vec3 convert_color_space(vec3 rgb) {
  if ((pc.flags & 8192u) != 0u && pc.lut_size > 1.0) {
    vec3 u = ((pc.flags & 16384u) != 0u) ? acescct_encode_vec3(rgb) : clamp(rgb, 0.0, 1.0);
    vec3 uvw = (clamp(u, 0.0, 1.0) * (pc.lut_size - 1.0) + 0.5) / pc.lut_size;
    vec3 mapped = texture(color_lut, uvw).rgb;
    uint dst_tf_lut = (pc.flags >> 7u) & 7u;
    if (dst_tf_lut == 0u) {
      return mapped;
    }
    return from_linear_rgb(clamp(mapped, 0.0, 1.0), dst_tf_lut);
  }
  rgb = clamp(rgb, 0.0, 1.0);
  uint src_tf = (pc.flags >> 4u) & 7u;
  uint dst_tf = (pc.flags >> 7u) & 7u;
  bool apply_gamut = (pc.flags & 8u) != 0u;
  bool is_hdr = (src_tf == 3u || src_tf == 4u);
  bool hdr_passthrough = ((pc.flags & 4096u) != 0u) && (dst_tf == 0u);
  if (!is_hdr && !apply_gamut && src_tf == dst_tf) {
    return rgb;
  }
  vec3 lin;
  if (is_hdr) {
    if (hdr_passthrough) {
      vec3 nits = (src_tf == 3u)
                      ? vec3(pq_to_nits(rgb.r), pq_to_nits(rgb.g), pq_to_nits(rgb.b))
                      : hlg_rgb_to_nits(rgb);
      lin = max(nits / 203.0, vec3(0.0));
    } else {
      lin = hdr_to_sdr_linear_rgb(rgb, src_tf, pc.hdr_peak_nits);
    }
  } else {
    lin = to_linear_rgb(rgb, src_tf);
  }
  if (apply_gamut) {
    lin = vec3(dot(pc.gamut_row0.xyz, lin),
               dot(pc.gamut_row1.xyz, lin),
               dot(pc.gamut_row2.xyz, lin));
    if (hdr_passthrough) {
      lin = max(lin, vec3(0.0));
    } else {
      lin = is_hdr ? gamut_clip_preserve_luma(lin) : max(lin, vec3(0.0));
    }
  }
  if (dst_tf == 0u) {
    return lin;
  }
  return from_linear_rgb(clamp(lin, 0.0, 1.0), dst_tf);
}

void main() {
  vec2 uv = apply_orientation_uv(v_uv);
  float y_raw = texture(tex_y, uv).r * pc.sample_scale;
  float u_raw = texture(tex_u, uv).r * pc.sample_scale;
  float v_raw = texture(tex_v, uv).r * pc.sample_scale;
  float a = clamp(texture(tex_a, uv).r * pc.sample_scale, 0.0, 1.0);
  float y = (y_raw - pc.y_offset) * pc.y_scale;
  float cb = (u_raw - pc.chroma_zero) * pc.chroma_scale;
  float cr = (v_raw - pc.chroma_zero) * pc.chroma_scale;
  vec3 rgb = vec3(y + pc.r_v * cr,
                  y + pc.g_u * cb + pc.g_v * cr,
                  y + pc.b_u * cb);
  rgb = convert_color_space(rgb);
  if ((pc.flags & 2048u) != 0u) {
    rgb *= a;
  }
  out_color = vec4(rgb, a);
}
