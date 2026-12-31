#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2  u_resolution;
  float u_angle;
  float u_blur_strength;
};

layout(set = 0, binding = 1) uniform sampler2D u_tex_a;
layout(set = 0, binding = 2) uniform sampler2D u_tex_b;

vec2 mirror_uv(vec2 uv) {
  vec2 m = mod(uv, 2.0);
  return mix(m, 2.0 - m, step(vec2(1.0), m));
}

void main() {
  float p = clamp(u_progress, 0.0, 1.0);
  float strength = clamp(u_blur_strength, 0.0, 1.5);
  float rad = radians(u_angle);
  vec2 dir = vec2(cos(rad), sin(rad));

  // Bell-shaped velocity peaking at the midpoint cut.
  float vel = pow(sin(p * 3.14159265), 1.4);
  vec2 blur_vec = dir * (0.14 * strength * vel);

  // Slide A out in first half, slide B in during second half.
  float slide_a = (p < 0.5) ? (p * p * 4.0) : 1.0;
  float slide_b = (p >= 0.5) ? ((1.0 - p) * (1.0 - p) * 4.0) : 1.0;
  vec2 base_uv = (p < 0.5)
      ? (v_uv + dir * (slide_a * 0.45 * strength))
      : (v_uv - dir * (slide_b * 0.45 * strength));

  vec4 acc = vec4(0.0);
  const int SAMPLES = 11;
  float total_w = 0.0;
  for (int i = 0; i < SAMPLES; ++i) {
    float t = (float(i) / float(SAMPLES - 1)) - 0.5;
    float w = 1.0 - abs(t) * 1.1;
    vec2 suv = mirror_uv(base_uv + blur_vec * t);
    vec4 s = (p < 0.5) ? texture(u_tex_a, suv) : texture(u_tex_b, suv);
    acc += s * w;
    total_w += w;
  }

  out_color = acc / total_w;
}
