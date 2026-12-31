#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2 u_resolution;
  float u_angle;
  float u_feather;
};

layout(set = 0, binding = 1) uniform sampler2D u_tex_a;
layout(set = 0, binding = 2) uniform sampler2D u_tex_b;

void main() {
  float p = clamp(u_progress, 0.0, 1.0);
  float rad = radians(u_angle);
  vec2 dir = vec2(cos(rad), sin(rad));

  // Project centered UV onto sweep direction and normalize to [0, 1].
  float max_proj = 0.5 * (abs(dir.x) + abs(dir.y));
  float proj = (dot(v_uv - vec2(0.5), dir) / max(max_proj, 1e-4)) * 0.5 + 0.5;

  float f = max(clamp(u_feather, 0.0, 0.5), 0.001);
  float edge = mix(-f, 1.0 + f, p);
  float mask = 1.0 - smoothstep(edge - f, edge + f, proj);

  vec4 col_a = texture(u_tex_a, v_uv);
  vec4 col_b = texture(u_tex_b, v_uv);
  out_color = mix(col_a, col_b, mask);
}
