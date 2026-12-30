#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 frag_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2 u_resolution;
};

layout(set = 0, binding = 1) uniform sampler2D u_src;

void main() {
  vec2 texel = vec2(1.0 / max(u_resolution.x, 1.0), 0.0);
  // 13-tap wide horizontal Gaussian blur (2px stride => +/-12px reach).
  const float w[7] = float[7](0.180, 0.160, 0.120, 0.075, 0.038, 0.015, 0.004);
  vec4 acc = texture(u_src, v_uv) * w[0];
  for (int i = 1; i <= 6; ++i) {
    vec2 off = texel * (float(i) * 2.2);
    acc += (texture(u_src, v_uv + off) + texture(u_src, v_uv - off)) * w[i];
  }
  frag_color = acc;
}
