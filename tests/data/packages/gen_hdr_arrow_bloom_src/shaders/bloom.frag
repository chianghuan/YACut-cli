#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 frag_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2 u_resolution;
  float u_bloom_gain;
};

layout(set = 0, binding = 1) uniform sampler2D u_vec;

void main() {
  vec4 center = texture(u_vec, v_uv);
  vec2 texel = 1.0 / max(u_resolution, vec2(1.0));
  vec4 halo = vec4(0.0);
  const float r = 4.0;
  halo += texture(u_vec, v_uv + vec2( r,  0.0) * texel);
  halo += texture(u_vec, v_uv + vec2(-r,  0.0) * texel);
  halo += texture(u_vec, v_uv + vec2( 0.0,  r) * texel);
  halo += texture(u_vec, v_uv + vec2( 0.0, -r) * texel);
  halo += texture(u_vec, v_uv + vec2( r,  r) * texel) * 0.7;
  halo += texture(u_vec, v_uv + vec2(-r,  r) * texel) * 0.7;
  halo += texture(u_vec, v_uv + vec2( r, -r) * texel) * 0.7;
  halo += texture(u_vec, v_uv + vec2(-r, -r) * texel) * 0.7;
  halo *= (1.0 / 6.8);
  vec4 glow = max(halo - vec4(0.15, 0.15, 0.15, 0.0), vec4(0.0)) * u_bloom_gain;
  frag_color = center + vec4(glow.rgb, clamp(glow.a, 0.0, 1.0) * (1.0 - center.a));
}
