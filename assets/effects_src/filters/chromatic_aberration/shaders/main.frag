#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2  u_resolution;
  float u_offset;
  float u_angle;
};

layout(set = 0, binding = 1) uniform sampler2D u_input;

void main() {
  vec2 centered = v_uv - vec2(0.5);
  float dist = length(centered) * 2.0;
  vec2 radial_dir = (dist > 1e-4) ? (centered / max(length(centered), 1e-4)) : vec2(1.0, 0.0);

  float rad = radians(u_angle);
  float c = cos(rad);
  float s = sin(rad);
  vec2 rot_dir = vec2(radial_dir.x * c - radial_dir.y * s, radial_dir.x * s + radial_dir.y * c);

  vec2 texel = vec2(1.0) / max(u_resolution, vec2(1.0));
  vec2 shift = rot_dir * (clamp(u_offset, 0.0, 30.0) * dist) * texel;

  float r = texture(u_input, clamp(v_uv + shift, vec2(0.0), vec2(1.0))).r;
  vec4 g_sample = texture(u_input, v_uv);
  float b = texture(u_input, clamp(v_uv - shift, vec2(0.0), vec2(1.0))).b;

  out_color = vec4(r, g_sample.g, b, g_sample.a);
}
