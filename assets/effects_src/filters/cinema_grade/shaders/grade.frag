#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2  u_resolution;
  float u_warmth;
  float u_contrast;
  float u_saturation;
};

layout(set = 0, binding = 1) uniform sampler2D u_input;

void main() {
  vec4 src = texture(u_input, v_uv);
  vec3 rgb = max(src.rgb, vec3(0.0));

  // Split-tone grade: teal shadows + golden highlights (or inverse for negative warmth).
  float luma = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
  vec3 shadow_tint = vec3(0.84, 0.96, 1.12);
  vec3 highlight_tint = vec3(1.18, 1.02, 0.80);
  vec3 warm_grade = rgb * mix(shadow_tint, highlight_tint, smoothstep(0.08, 0.85, luma));
  vec3 cool_grade = rgb * mix(highlight_tint, shadow_tint, smoothstep(0.08, 0.85, luma));
  float w = clamp(u_warmth, -1.0, 1.5);
  rgb = (w >= 0.0) ? mix(rgb, warm_grade, w) : mix(rgb, cool_grade, -w);

  // Filmic contrast around mid-grey pivot with soft highlight roll-off.
  float c = clamp(u_contrast, 0.5, 2.0);
  vec3 pivoted = (rgb - vec3(0.18)) * c + vec3(0.18);
  pivoted = max(pivoted, vec3(0.0));
  // Soft shoulder roll-off above 0.85 to avoid harsh highlight clipping.
  vec3 shoulder = 0.85 + (pivoted - 0.85) / (vec3(1.0) + max(pivoted - 0.85, vec3(0.0)) * 0.85);
  rgb = mix(pivoted, shoulder, step(vec3(0.85), pivoted));

  // Luminance-preserving saturation adjustment.
  float graded_luma = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
  rgb = mix(vec3(graded_luma), rgb, clamp(u_saturation, 0.0, 2.0));

  out_color = vec4(max(rgb, vec3(0.0)), src.a);
}
