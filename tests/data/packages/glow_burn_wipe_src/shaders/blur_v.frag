// shaders/blur_v.frag (GLSL 450, Vulkan 1.1 Core)
// Separable 9-tap directional Gaussian blur pass; supports both vertical blur and
// arbitrary ping-pong horizontal/vertical wide bloom passes via u_blur_dir + u_blur_radius.
#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;        // system
  float u_duration_sec;    // system
  vec2  u_resolution;      // system
  vec2  u_blur_dir;        // lua-driven axis vector, e.g. (0, 1) or (1, 0)
  float u_blur_radius;     // lua-driven step multiplier in pass texels
};

layout(set = 0, binding = 1) uniform sampler2D u_src;

void main() {
  vec2 texel = max(u_blur_radius, 0.5) / max(u_resolution, vec2(1.0));
  vec2 step_uv = u_blur_dir * texel;

  const float w0 = 0.2270270270;
  const float w1 = 0.1945945946;
  const float w2 = 0.1216216216;
  const float w3 = 0.0540540541;
  const float w4 = 0.0162162162;

  vec4 acc = texture(u_src, clamp(v_uv, vec2(0.0), vec2(1.0))) * w0;
  acc += (texture(u_src, clamp(v_uv + step_uv * 1.0, vec2(0.0), vec2(1.0))) +
          texture(u_src, clamp(v_uv - step_uv * 1.0, vec2(0.0), vec2(1.0)))) * w1;
  acc += (texture(u_src, clamp(v_uv + step_uv * 2.0, vec2(0.0), vec2(1.0))) +
          texture(u_src, clamp(v_uv - step_uv * 2.0, vec2(0.0), vec2(1.0)))) * w2;
  acc += (texture(u_src, clamp(v_uv + step_uv * 3.0, vec2(0.0), vec2(1.0))) +
          texture(u_src, clamp(v_uv - step_uv * 3.0, vec2(0.0), vec2(1.0)))) * w3;
  acc += (texture(u_src, clamp(v_uv + step_uv * 4.0, vec2(0.0), vec2(1.0))) +
          texture(u_src, clamp(v_uv - step_uv * 4.0, vec2(0.0), vec2(1.0)))) * w4;

  out_color = vec4(acc.rgb, clamp(acc.a, 0.0, 1.0));
}
