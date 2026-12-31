#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2  u_resolution;
  float u_threshold;
  float u_radius;
};

layout(set = 0, binding = 1) uniform sampler2D u_input;

vec3 extract_bright(vec2 uv, float thresh) {
  vec3 c = max(texture(u_input, clamp(uv, vec2(0.0), vec2(1.0))).rgb, vec3(0.0));
  float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));
  float knee = 0.15;
  float soft = clamp((luma - thresh + knee) / (2.0 * knee), 0.0, 1.0);
  float contrib = max(luma - thresh, 0.0) + soft * soft * knee * 0.5;
  return c * (contrib / max(luma, 1e-4));
}

void main() {
  float r = clamp(u_radius, 1.0, 32.0) * 0.5;
  float thresh = clamp(u_threshold, 0.0, 1.5);
  vec2 texel = vec2(1.0 / max(u_resolution.x, 1.0), 0.0);

  const float w[7] = float[7](0.180, 0.160, 0.120, 0.075, 0.038, 0.015, 0.004);
  float step_px = r / 3.0;
  vec3 acc = extract_bright(v_uv, thresh) * w[0];
  float weight_sum = w[0];

  for (int i = 1; i <= 6; ++i) {
    vec2 off = texel * (float(i) * step_px);
    acc += (extract_bright(v_uv + off, thresh) + extract_bright(v_uv - off, thresh)) * w[i];
    weight_sum += 2.0 * w[i];
  }

  out_color = vec4(acc / weight_sum, 1.0);
}
