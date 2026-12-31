#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2  u_resolution;
  float u_radius;
};

layout(set = 0, binding = 1) uniform sampler2D u_src;

void main() {
  float r = clamp(u_radius, 0.0, 40.0);
  if (r <= 0.01) {
    out_color = texture(u_src, v_uv);
    return;
  }

  vec2 texel = vec2(1.0 / max(u_resolution.x, 1.0), 0.0);
  float sigma = max(r * 0.45, 0.5);
  float inv_2sigma2 = 1.0 / (2.0 * sigma * sigma);
  float step_px = r / 6.0;

  vec4 acc = texture(u_src, v_uv);
  float weight_sum = 1.0;

  for (int i = 1; i <= 6; ++i) {
    float dist = float(i) * step_px;
    float w = exp(-(dist * dist) * inv_2sigma2);
    vec2 off = texel * dist;
    acc += (texture(u_src, clamp(v_uv + off, vec2(0.0), vec2(1.0))) +
            texture(u_src, clamp(v_uv - off, vec2(0.0), vec2(1.0)))) * w;
    weight_sum += 2.0 * w;
  }

  out_color = acc / weight_sum;
}
