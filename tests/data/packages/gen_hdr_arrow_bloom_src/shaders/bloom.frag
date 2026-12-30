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
    vec2 off = texel * (float(i) * 2.4);
    blur += (texture(u_blur, v_uv + off) + texture(u_blur, v_uv - off)) * w[i];
  }

  vec4 center = texture(u_vec, v_uv);

  // Vivid neon breathing (3 cycles across 4s, strong 0.35x <-> 1.75x swing).
  float breath = 0.5 + 0.5 * sin(u_progress * 6.2831853 * 3.0 - 1.5707963);
  float pulse = 0.35 + 1.40 * breath;
  float gain = u_bloom_gain * pulse;

  // Preserve electric cyan/magenta saturation in the wide outer neon halo.
  vec3 halo_rgb = blur.rgb * gain * 1.45;
  float halo_a = clamp(blur.a * gain * 1.15, 0.0, 0.96);

  // Pure white hot inner core + saturated neon corona.
  float white_core = smoothstep(0.72, 0.98, min(center.r, min(center.g, center.b)));
  vec3 core_rgb = mix(center.rgb * (1.0 + 0.45 * breath), vec3(1.0 + 0.35 * breath), white_core);
  float out_a = clamp(center.a + halo_a * (1.0 - center.a), 0.0, 1.0);
  vec3 out_rgb = core_rgb * center.a + halo_rgb * (1.0 - 0.45 * center.a);
  frag_color = vec4(out_rgb, out_a);
}
