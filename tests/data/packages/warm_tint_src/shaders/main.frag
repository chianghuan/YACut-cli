// shaders/main.frag (GLSL 450, Vulkan 1.1 Core)
// Single-input filter: pure color temperature tint, no chromatic aberration.
#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;       // system
  float u_duration_sec;   // system
  vec2  u_resolution;     // system
  vec4  u_tint_color;     // param: "tint_color" (linear RGBA, a = mix amount)
};

layout(set = 0, binding = 1) uniform sampler2D u_tex_a;

void main() {
  vec4 center = texture(u_tex_a, v_uv);
  float mix_amt = clamp(u_tint_color.a, 0.0, 1.0);
  vec3 rgb = mix(center.rgb, center.rgb * u_tint_color.rgb, mix_amt);
  out_color = vec4(rgb, center.a);
}
