// shaders/main.frag (GLSL 450, Vulkan 1.1 Core)
// Single-input filter: radial chromatic aberration + color tint + smooth vignette.
#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;       // system
  float u_duration_sec;   // system
  vec2  u_resolution;     // system
  float u_strength;       // param: "strength"
  float u_vignette;       // param: "vignette"
  vec4  u_tint_color;     // param: "tint_color" (线性光 RGBA)
};

layout(set = 0, binding = 1) uniform sampler2D u_tex_a;

void main() {
  vec2 delta = v_uv - vec2(0.5, 0.5);
  float dist = length(delta);
  vec2 shift = delta * (0.018 * clamp(u_strength, 0.0, 2.0));

  vec4 center = texture(u_tex_a, v_uv);
  float r = texture(u_tex_a, clamp(v_uv + shift, vec2(0.0), vec2(1.0))).r;
  float g = center.g;
  float b = texture(u_tex_a, clamp(v_uv - shift, vec2(0.0), vec2(1.0))).b;

  vec3 rgb = vec3(r, g, b);
  float tint_mix = clamp(u_strength * 0.35 * u_tint_color.a, 0.0, 0.85);
  rgb = mix(rgb, rgb * u_tint_color.rgb, tint_mix);

  float vig = 1.0 - clamp(u_vignette, 0.0, 1.0) * smoothstep(0.28, 0.85, dist);
  out_color = vec4(rgb * vig, center.a);
}
