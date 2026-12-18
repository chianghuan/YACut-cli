// shaders/glow_extract_h.frag (GLSL 450, Vulkan 1.1 Core)
// Pass 1: Extracts the bright burning ember mask along the noise burn front and
// applies a 9-tap separable horizontal Gaussian blur using 1.0 / u_resolution.x.
#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;        // system
  float u_duration_sec;    // system
  vec2  u_resolution;      // system
  float u_burn_threshold;  // lua-derived: eased S-curve threshold in [0, 1]
  float u_edge_width;      // lua-derived: aspect-aware ember band width
  float u_glow_gain;       // lua-derived: bloom extraction strength
  vec4  u_edge_color;      // lua-derived: warm-shifted ember RGBA (linear in rgba16f)
};

layout(set = 0, binding = 1) uniform sampler2D u_tex_a;
layout(set = 0, binding = 2) uniform sampler2D u_tex_b;
layout(set = 0, binding = 3) uniform sampler2D u_noise;

vec3 sample_ember(vec2 uv) {
  vec2 suv = clamp(uv, vec2(0.0), vec2(1.0));
  float n = texture(u_noise, suv).r;

  float edge = max(u_edge_width, 0.0005);
  float threshold = mix(-edge, 1.0 + edge, clamp(u_burn_threshold, 0.0, 1.0));
  float mask = smoothstep(threshold - edge, threshold + edge, n);
  float band = (1.0 - abs(mask * 2.0 - 1.0)) * step(0.0005, u_edge_width);

  vec3 col_a = texture(u_tex_a, suv).rgb;
  vec3 col_b = texture(u_tex_b, suv).rgb;
  vec3 base_rgb = mix(col_b, col_a, mask);
  float luma = dot(base_rgb, vec3(0.2126, 0.7152, 0.0722));

  float gain = max(u_glow_gain, 0.0);
  float ember_weight = pow(clamp(band, 0.0, 1.0), 1.25) * gain * (0.8 + 0.45 * clamp(luma, 0.0, 2.0));
  vec3 ember_rgb = u_edge_color.rgb * (ember_weight * u_edge_color.a);
  vec3 highlight_tint = base_rgb * (band * band * 0.25 * gain);
  return ember_rgb + highlight_tint;
}

void main() {
  float texel_x = 1.0 / max(u_resolution.x, 1.0);

  const float w0 = 0.2270270270;
  const float w1 = 0.1945945946;
  const float w2 = 0.1216216216;
  const float w3 = 0.0540540541;
  const float w4 = 0.0162162162;

  vec3 acc = sample_ember(v_uv) * w0;
  acc += (sample_ember(v_uv + vec2( 1.0 * texel_x, 0.0)) +
          sample_ember(v_uv - vec2( 1.0 * texel_x, 0.0))) * w1;
  acc += (sample_ember(v_uv + vec2( 2.0 * texel_x, 0.0)) +
          sample_ember(v_uv - vec2( 2.0 * texel_x, 0.0))) * w2;
  acc += (sample_ember(v_uv + vec2( 3.0 * texel_x, 0.0)) +
          sample_ember(v_uv - vec2( 3.0 * texel_x, 0.0))) * w3;
  acc += (sample_ember(v_uv + vec2( 4.0 * texel_x, 0.0)) +
          sample_ember(v_uv - vec2( 4.0 * texel_x, 0.0))) * w4;

  float peak = max(acc.r, max(acc.g, acc.b));
  out_color = vec4(acc, clamp(peak, 0.0, 1.0));
}
