#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2 u_resolution;
  float u_curve;
};

layout(set = 0, binding = 1) uniform sampler2D u_tex_a;
layout(set = 0, binding = 2) uniform sampler2D u_tex_b;

void main() {
  float p = clamp(u_progress, 0.0, 1.0);
  float smooth_p = p * p * (3.0 - 2.0 * p);
  float t = mix(p, smooth_p, clamp(u_curve, 0.0, 1.0));
  vec4 col_a = texture(u_tex_a, v_uv);
  vec4 col_b = texture(u_tex_b, v_uv);
  out_color = mix(col_a, col_b, t);
}
