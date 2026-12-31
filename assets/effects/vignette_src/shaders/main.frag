#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2  u_resolution;
  float u_strength;
  float u_radius;
  float u_softness;
};

layout(set = 0, binding = 1) uniform sampler2D u_input;

void main() {
  vec4 src = texture(u_input, v_uv);
  float aspect = u_resolution.x / max(u_resolution.y, 1.0);
  vec2 centered = (v_uv - vec2(0.5)) * vec2(aspect, 1.0);
  float dist = length(centered) / max(0.5 * length(vec2(aspect, 1.0)), 1e-4);

  float r = clamp(u_radius, 0.1, 1.5);
  float soft = max(clamp(u_softness, 0.01, 1.0), 0.01);
  float edge0 = max(0.0, r - soft * 0.5);
  float edge1 = r + soft * 0.5;
  float falloff = smoothstep(edge0, edge1, dist);
  float vig = 1.0 - clamp(u_strength, 0.0, 1.0) * falloff;

  out_color = vec4(src.rgb * vig, src.a);
}
