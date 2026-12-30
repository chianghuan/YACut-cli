#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2  u_resolution;
  float u_slats;
  vec4  u_accent_color;
};

layout(set = 0, binding = 1) uniform sampler2D u_tex_a;
layout(set = 0, binding = 2) uniform sampler2D u_tex_b;

void main() {
  vec4 a = texture(u_tex_a, v_uv);
  vec4 b = texture(u_tex_b, v_uv);

  // Diagonal architectural shutter slats with smooth S-curve progress
  float p = u_progress * u_progress * (3.0 - 2.0 * u_progress);
  float diag = v_uv.x * 0.78 + v_uv.y * 0.22;
  float slat_phase = fract(diag * max(u_slats, 2.0));
  float local_threshold = mix(-0.15, 1.15, p) - (diag - 0.5) * 0.28;

  float reveal = smoothstep(local_threshold - 0.06, local_threshold + 0.06, slat_phase);
  float edge_glow = (1.0 - abs(reveal * 2.0 - 1.0)) * sin(u_progress * 3.14159265);

  vec4 base = mix(b, a, reveal);
  vec3 accent = u_accent_color.rgb * (edge_glow * 0.55 * u_accent_color.a);
  out_color = vec4(base.rgb + accent, max(base.a, b.a));
}
