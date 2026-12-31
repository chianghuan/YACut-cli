#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2  u_resolution;
  float u_amount;
  float u_size;
};

layout(set = 0, binding = 1) uniform sampler2D u_input;

float hash13(vec3 p3) {
  p3 = fract(p3 * 0.1031);
  p3 += dot(p3, p3.zyx + 31.32);
  return fract((p3.x + p3.y) * p3.z);
}

void main() {
  vec4 src = texture(u_input, v_uv);
  float grain_size = max(u_size, 0.5);
  vec2 cell = floor((v_uv * u_resolution) / grain_size);
  float frame_seed = floor(u_progress * max(u_duration_sec, 0.001) * 60.0);

  // Approximate Gaussian grain via sum of two uniform hashes.
  float n1 = hash13(vec3(cell, frame_seed));
  float n2 = hash13(vec3(cell + vec2(17.0, 31.0), frame_seed + 13.0));
  float noise = (n1 + n2) - 1.0;

  // Weight grain strongest in midtones, tapering off in deep blacks and peak highlights.
  float luma = dot(src.rgb, vec3(0.2126, 0.7152, 0.0722));
  float midtone_weight = 1.0 - 0.65 * abs(clamp(luma, 0.0, 1.0) * 2.0 - 1.0);
  vec3 rgb = max(src.rgb + vec3(noise * clamp(u_amount, 0.0, 0.5) * midtone_weight), vec3(0.0));
  out_color = vec4(rgb, src.a);
}
