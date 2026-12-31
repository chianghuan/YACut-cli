#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2  u_resolution;
  float u_intensity;
  vec4  u_color;
};

layout(set = 0, binding = 1) uniform sampler2D u_tex_a;
layout(set = 0, binding = 2) uniform sampler2D u_tex_b;

void main() {
  float p = clamp(u_progress, 0.0, 1.0);
  vec4 col_a = texture(u_tex_a, v_uv);
  vec4 col_b = texture(u_tex_b, v_uv);

  // Crisp cut at midpoint hidden under the peak exposure flash.
  vec4 base = (p < 0.5) ? col_a : col_b;
  float bell = pow(sin(p * 3.14159265), 1.6);
  float flash = bell * max(u_intensity, 0.0) * u_color.a;

  // Lift exposure and blend toward the flash color smoothly.
  vec3 lifted = base.rgb * (1.0 + flash * 1.4) + u_color.rgb * (flash * 0.85);
  vec3 rgb = mix(base.rgb, lifted, clamp(bell * 1.25, 0.0, 1.0));
  out_color = vec4(rgb, base.a);
}
