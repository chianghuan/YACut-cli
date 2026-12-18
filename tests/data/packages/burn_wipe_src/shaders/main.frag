// shaders/main.frag (GLSL 450, Vulkan 1.1 Core)
#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;       // system
  float u_duration_sec;   // system
  vec2  u_resolution;     // system
  float u_intensity;      // param: "intensity"
  float u_edge_width;     // param: "edge_width"
  vec4  u_edge_color;     // param: "edge_color" (线性光 RGBA)
};

layout(set = 0, binding = 1) uniform sampler2D u_tex_a;
layout(set = 0, binding = 2) uniform sampler2D u_tex_b;
layout(set = 0, binding = 3) uniform sampler2D u_noise;

void main() {
  vec4 col_a = texture(u_tex_a, v_uv);
  vec4 col_b = texture(u_tex_b, v_uv);
  float n = texture(u_noise, v_uv).r;
  float edge = max(u_edge_width, 0.001) * sin(u_progress * 3.14159265);
  float mask = smoothstep(u_progress - edge, u_progress + edge, n);
  float glow = (1.0 - abs(mask * 2.0 - 1.0)) * u_intensity * step(0.001, edge);
  vec4 base = mix(col_b, col_a, mask);
  out_color = vec4(base.rgb + u_edge_color.rgb * glow * u_edge_color.a, max(base.a, glow * u_edge_color.a));
}
