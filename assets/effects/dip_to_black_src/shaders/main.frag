#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2  u_resolution;
  vec4  u_color;
  float u_hold;
};

layout(set = 0, binding = 1) uniform sampler2D u_tex_a;
layout(set = 0, binding = 2) uniform sampler2D u_tex_b;

void main() {
  float p = clamp(u_progress, 0.0, 1.0);
  float half_hold = clamp(u_hold, 0.0, 0.5) * 0.5;
  float t1 = max(0.5 - half_hold, 0.001);
  float t2 = min(0.5 + half_hold, 0.999);

  vec4 col_a = texture(u_tex_a, v_uv);
  vec4 col_b = texture(u_tex_b, v_uv);

  if (p < t1) {
    float k = smoothstep(0.0, t1, p);
    out_color = mix(col_a, u_color, k);
  } else if (p <= t2) {
    out_color = u_color;
  } else {
    float k = smoothstep(t2, 1.0, p);
    out_color = mix(u_color, col_b, k);
  }
}
