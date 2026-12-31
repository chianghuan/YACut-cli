#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2  u_resolution;
  float u_in_black;
  float u_in_white;
  float u_gamma;
  float u_out_black;
  float u_out_white;
  vec3  u_wb_gain;
  float u_intensity;
};

layout(set = 0, binding = 1) uniform sampler2D u_input;

// Official Academy ACEScct (S-2016-001) shaper constants.
const float ACES_CUT1  = 0.0078125;           // 2^-7
const float ACES_CUT2  = 0.155251141552511;   // linear_to_acescct(CUT1)
const float ACES_A     = 10.5402377416545;
const float ACES_B     = 0.0729055341958355;  // linear_to_acescct(0.0)
const float ACES_WHITE = 0.5547945205479452;  // 9.72 / 17.52 = linear_to_acescct(1.0)
const float ACES_SPAN  = ACES_WHITE - ACES_B;

float linear_to_acescct_ch(float lin) {
  float x = max(lin, 0.0);
  if (x <= ACES_CUT1) {
    return ACES_A * x + ACES_B;
  }
  return (log2(x) + 9.72) / 17.52;
}

vec3 linear_to_acescct(vec3 lin) {
  return vec3(
    linear_to_acescct_ch(lin.r),
    linear_to_acescct_ch(lin.g),
    linear_to_acescct_ch(lin.b)
  );
}

float acescct_to_linear_ch(float cct) {
  if (cct <= ACES_CUT2) {
    return max((cct - ACES_B) / ACES_A, 0.0);
  }
  return exp2(min(cct, 1.05) * 17.52 - 9.72);
}

vec3 acescct_to_linear(vec3 cct) {
  return vec3(
    acescct_to_linear_ch(cct.r),
    acescct_to_linear_ch(cct.g),
    acescct_to_linear_ch(cct.b)
  );
}

// Midtone gamma pow(x, 1/gamma) with C1-continuous linear HDR extension above 1.0.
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
  vec4 src = texture(u_input, v_uv);
  float alpha = clamp(src.a, 0.0, 1.0);
  if (alpha <= 1e-5) {
    out_color = vec4(0.0);
    return;
  }

  // Unpremultiply linear RGB (preserving HDR > 1.0).
  vec3 orig_lin = max(src.rgb / alpha, vec3(0.0));

  // Linear white-balance gain before perceptual log shaping.
  vec3 lin = orig_lin * max(u_wb_gain, vec3(0.0));

  // Convert Linear -> normalized ACEScct [0..1 for SDR, >1 for HDR].
  vec3 p = (linear_to_acescct(lin) - vec3(ACES_B)) / ACES_SPAN;

  // Input levels remap.
  float in_b = clamp(u_in_black, -0.2, 0.5);
  float in_w = clamp(u_in_white, 0.5, 1.5);
  float in_span = max(in_w - in_b, 1e-4);
  vec3 x = (p - vec3(in_b)) / in_span;

  // Midtone gamma.
  float inv_gamma = 1.0 / clamp(u_gamma, 0.25, 4.0);
  vec3 g = vec3(
    apply_gamma_ch(x.r, inv_gamma),
    apply_gamma_ch(x.g, inv_gamma),
    apply_gamma_ch(x.b, inv_gamma)
  );

  // Output levels remap.
  float out_b = clamp(u_out_black, 0.0, 0.5);
  float out_w = clamp(u_out_white, 0.5, 1.2);
  vec3 p_out = vec3(out_b) + g * (out_w - out_b);

  // Convert back to Linear and blend with original by intensity.
  vec3 cct_out = p_out * ACES_SPAN + vec3(ACES_B);
  vec3 graded_lin = acescct_to_linear(cct_out);

  float amt = clamp(u_intensity, 0.0, 1.0);
  vec3 final_lin = mix(orig_lin, graded_lin, amt);

  // Re-premultiply by original alpha.
  out_color = vec4(max(final_lin, vec3(0.0)) * alpha, alpha);
}
