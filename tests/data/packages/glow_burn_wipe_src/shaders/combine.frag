// shaders/combine.frag (GLSL 450, Vulkan 1.1 Core)
// Final pass: mixes A/B along the noise burn mask, renders the crisp ember edge,
// and composites the multi-pass additive soft bloom halo from u_glow.
#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;        // system
  float u_duration_sec;    // system
  vec2  u_resolution;      // system
  float u_burn_threshold;  // lua-derived: eased S-curve threshold in [0, 1]
  float u_edge_width;      // lua-derived: aspect-aware ember band width
  float u_glow_gain;       // lua-derived: bloom & ember boost (0 when short-circuited)
  vec4  u_edge_color;      // lua-derived: warm-shifted ember RGBA (linear in rgba16f)
};

layout(set = 0, binding = 1) uniform sampler2D u_tex_a;
layout(set = 0, binding = 2) uniform sampler2D u_tex_b;
layout(set = 0, binding = 3) uniform sampler2D u_noise;
layout(set = 0, binding = 4) uniform sampler2D u_glow;

void main() {
  vec4 col_a = texture(u_tex_a, v_uv);
  vec4 col_b = texture(u_tex_b, v_uv);
  float n = texture(u_noise, v_uv).r;
  vec3 bloom = texture(u_glow, v_uv).rgb;

  float edge = max(u_edge_width, 0.0005);
  float threshold = mix(-edge, 1.0 + edge, clamp(u_burn_threshold, 0.0, 1.0));
  float mask = smoothstep(threshold - edge, threshold + edge, n);
  float band = (1.0 - abs(mask * 2.0 - 1.0)) * step(0.0005, u_edge_width);

  vec4 base = mix(col_b, col_a, mask);

  // Crisp glowing ember core along the burn edge
  float core = band * band;
  float core_gain = 0.55 + 0.50 * max(u_glow_gain, 0.0);
  vec3 ember_core = u_edge_color.rgb * (core * core_gain * u_edge_color.a);

  // Wide soft multi-pass bloom halo (zero when u_glow is builtin:black)
  vec3 soft_halo = bloom * 1.15;
  float halo_peak = max(soft_halo.r, max(soft_halo.g, soft_halo.b));
  float out_alpha = max(base.a, clamp(core * u_edge_color.a + halo_peak, 0.0, 1.0));

  out_color = vec4(base.rgb + ember_core + soft_halo, out_alpha);
}
