#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0) uniform sampler2D tex_src;
layout(set = 0, binding = 4) uniform sampler3D color_lut;

layout(push_constant) uniform ColorGradePC {
  vec4 wb_gain;
  vec4 domain_min;
  vec4 domain_max;
  float in_black;
  float in_white;
  float gamma;
  float out_black;
  float out_white;
  float lut_intensity;
  float intensity;
  float lut_size;
  uint flags;
  uint lut_space;
  uint src_transfer;
  uint dst_transfer;
} pc;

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
  float x = max(lin, 0.0);
  if (x <= 0.0078125) {
    return 10.5402377416545 * x + 0.0729055341958355;
  }
  return (log2(x) + 9.72) / 17.52;
}

vec3 acescct_encode_vec3(vec3 c) {
  return vec3(acescct_encode_ch(c.r), acescct_encode_ch(c.g), acescct_encode_ch(c.b));
}

float acescct_decode_ch(float cct) {
  if (cct <= 0.155251141552511) {
    return max((cct - 0.0729055341958355) / 10.5402377416545, 0.0);
  }
  return exp2(min(cct, 1.05) * 17.52 - 9.72);
}

float apply_gamma_ch(float x, float inv_gamma) {
  if (x <= 0.0) {
    return 0.0;
  }
  if (x <= 1.0) {
    return pow(x, inv_gamma);
  }
  return 1.0 + (x - 1.0) * min(inv_gamma, 2.0);
}

void main() {
  vec4 src = texture(tex_src, v_uv);
  float alpha = clamp(src.a, 0.0, 1.0);
  if (alpha <= 1e-5) {
    out_color = vec4(0.0);
    return;
  }

  vec3 unpremult = max(src.rgb / alpha, vec3(0.0));
  vec3 orig_lin = (pc.src_transfer == 0u) ? unpremult : to_linear_rgb(unpremult, pc.src_transfer);
  vec3 lin = orig_lin;

  // 1. Optional linear white-balance gain.
  if ((pc.flags & 1u) != 0u) {
    lin = lin * max(pc.wb_gain.xyz, vec3(0.0));
  }

  // 2. Optional ACEScct Log2 perceptual levels (matches levels.frag).
  if ((pc.flags & 2u) != 0u) {
    const float ACES_B = 0.0729055341958355;
    const float ACES_WHITE = 0.5547945205479452;
    const float ACES_SPAN = ACES_WHITE - ACES_B;

    vec3 cct = acescct_encode_vec3(max(lin, vec3(0.0)));
    vec3 p = (cct - vec3(ACES_B)) / ACES_SPAN;

    float in_b = clamp(pc.in_black, -0.2, 0.5);
    float in_w = clamp(pc.in_white, 0.5, 1.5);
    float in_span = max(in_w - in_b, 1e-4);
    vec3 x = (p - vec3(in_b)) / in_span;

    float inv_gamma = 1.0 / clamp(pc.gamma, 0.25, 4.0);
    vec3 g = vec3(
        apply_gamma_ch(x.r, inv_gamma),
        apply_gamma_ch(x.g, inv_gamma),
        apply_gamma_ch(x.b, inv_gamma));

    float out_b = clamp(pc.out_black, 0.0, 0.5);
    float out_w = clamp(pc.out_white, 0.5, 1.2);
    vec3 p_out = vec3(out_b) + g * (out_w - out_b);
    vec3 cct_out = p_out * ACES_SPAN + vec3(ACES_B);
    lin = vec3(
        acescct_decode_ch(cct_out.r),
        acescct_decode_ch(cct_out.g),
        acescct_decode_ch(cct_out.b));
  }

  // 3. Optional 3D Look LUT (pre-baked linear working-space output).
  if ((pc.flags & 4u) != 0u && pc.lut_size > 1.0 && pc.lut_intensity > 0.0) {
    vec3 enc = lin;
    if (pc.lut_space == 0u) {
      enc = vec3(linear_to_srgb_ch(lin.r), linear_to_srgb_ch(lin.g), linear_to_srgb_ch(lin.b));
    } else if (pc.lut_space == 1u) {
      enc = vec3(linear_to_bt709_ch(lin.r), linear_to_bt709_ch(lin.g), linear_to_bt709_ch(lin.b));
    } else if (pc.lut_space == 2u) {
      enc = acescct_encode_vec3(max(lin, vec3(0.0)));
    }
    vec3 span = max(pc.domain_max.xyz - pc.domain_min.xyz, vec3(1e-6));
    vec3 norm_u = clamp((enc - pc.domain_min.xyz) / span, vec3(0.0), vec3(1.0));
    vec3 uvw = (norm_u * (pc.lut_size - 1.0) + 0.5) / pc.lut_size;
    vec3 lut_lin = max(texture(color_lut, uvw).rgb, vec3(0.0));
    lin = mix(lin, lut_lin, clamp(pc.lut_intensity, 0.0, 1.0));
  }

  float amt = clamp(pc.intensity, 0.0, 1.0);
  vec3 final_lin = max(mix(orig_lin, max(lin, vec3(0.0)), amt), vec3(0.0));
  vec3 out_rgb = (pc.dst_transfer == 0u)
                     ? final_lin
                     : from_linear_rgb(clamp(final_lin, vec3(0.0), vec3(1.0)), pc.dst_transfer);
  out_color = vec4(out_rgb * alpha, alpha);
}
