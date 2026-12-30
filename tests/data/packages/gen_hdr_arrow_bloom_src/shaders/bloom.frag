#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 frag_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2 u_resolution;
  float u_bloom_gain;
};

layout(set = 0, binding = 1) uniform sampler2D u_vec;
layout(set = 0, binding = 2) uniform sampler2D u_blur;

void main() {
  vec2 texel = vec2(0.0, 1.0 / max(u_resolution.y, 1.0));
  const float w[7] = float[7](0.180, 0.160, 0.120, 0.075, 0.038, 0.015, 0.004);
  vec4 blur = texture(u_blur, v_uv) * w[0];
  for (int i = 1; i <= 6; ++i) {
    vec2 off = texel * (float(i) * 2.2);
    blur += (texture(u_blur, v_uv + off) + texture(u_blur, v_uv - off)) * w[i];
  }

  vec4 center = texture(u_vec, v_uv);
  // Vivid fluorescent breathing pulse (3 cycles over clip duration, 0.45x -> 1.55x swing).
  float breath = 0.5 + 0.5 * sin(u_progress * 6.2831853 * 3.0 - 1.5707963);
  float pulse = 0.45 + 1.10 * breath;
  float gain = u_bloom_gain * pulse;

  // Vivid neon amber-gold fluorescence halo + breathing white-hot core.
  vec3 halo_rgb = blur.rgb * vec3(1.35, 0.85, 0.32) * gain * 1.25;
  float halo_a = clamp(blur.a * gain * 1.05, 0.0, 0.96);

  vec3 core_rgb =
      center.rgb * (1.0 + (0.35 + 0.65 * breath) * center.a) +
      vec3(0.65, 0.50, 0.22) * (0.45 + 0.55 * breath) * center.a;
  float out_a = clamp(center.a + halo_a * (1.0 - center.a), 0.0, 1.0);
  vec3 out_rgb = core_rgb + halo_rgb * (1.0 - 0.28 * center.a);
  frag_color = vec4(out_rgb, out_a);
}
