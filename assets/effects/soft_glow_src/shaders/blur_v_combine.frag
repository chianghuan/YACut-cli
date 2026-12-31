#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2  u_resolution;
  float u_intensity;
  float u_radius;
};

layout(set = 0, binding = 1) uniform sampler2D u_input;
layout(set = 0, binding = 2) uniform sampler2D u_glow;

void main() {
  vec4 src = texture(u_input, v_uv);
  float r = clamp(u_radius, 1.0, 32.0);
  vec2 texel = vec2(0.0, 1.0 / max(u_resolution.y, 1.0));

  const float w[7] = float[7](0.180, 0.160, 0.120, 0.075, 0.038, 0.015, 0.004);
  float step_px = r / 3.0;
  vec3 glow = texture(u_glow, v_uv).rgb * w[0];
  float weight_sum = w[0];

  for (int i = 1; i <= 6; ++i) {
    vec2 off = texel * (float(i) * step_px);
    glow += (texture(u_glow, clamp(v_uv + off, vec2(0.0), vec2(1.0))).rgb +
             texture(u_glow, clamp(v_uv - off, vec2(0.0), vec2(1.0))).rgb) * w[i];
    weight_sum += 2.0 * w[i];
  }

  glow /= weight_sum;
  vec3 rgb = src.rgb + glow * clamp(u_intensity, 0.0, 2.5);
  out_color = vec4(rgb, src.a);
}
