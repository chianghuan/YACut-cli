#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2 u_resolution;
  float u_strength;
};

layout(set = 0, binding = 1) uniform sampler2D u_tex_a;
layout(set = 0, binding = 2) uniform sampler2D u_tex_b;

void main() {
  float p = clamp(u_progress, 0.0, 1.0);
  float s = clamp(u_strength, 0.0, 1.0);
  float bell = sin(p * 3.14159265);
  float blur_amt = s * 0.22 * bell;

  vec2 to_center = vec2(0.5) - v_uv;
  // Scale A inward and B outward from zoom punch.
  float scale_a = 1.0 - p * s * 0.35;
  float scale_b = 1.0 + (1.0 - p) * s * 0.35;

  vec4 acc_a = vec4(0.0);
  vec4 acc_b = vec4(0.0);
  float total_w = 0.0;

  const int SAMPLES = 12;
  for (int i = 0; i < SAMPLES; ++i) {
    float frac = float(i) / float(SAMPLES - 1);
    float w = 1.0 - frac * 0.6;
    vec2 uv_a = clamp(vec2(0.5) - to_center * scale_a + to_center * (frac * blur_amt), vec2(0.0), vec2(1.0));
    vec2 uv_b = clamp(vec2(0.5) - to_center * scale_b - to_center * (frac * blur_amt), vec2(0.0), vec2(1.0));
    acc_a += texture(u_tex_a, uv_a) * w;
    acc_b += texture(u_tex_b, uv_b) * w;
    total_w += w;
  }

  acc_a /= total_w;
  acc_b /= total_w;

  float mix_t = smoothstep(0.15, 0.85, p);
  out_color = mix(acc_a, acc_b, mix_t);
}
