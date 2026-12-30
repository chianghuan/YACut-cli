// Pure Body-Only plaintext shader (no #version, no UBO layout boilerplate!)
vec4 effect_main(vec2 uv) {
  vec4 src = texture(u_input, uv);
  float luma = dot(src.rgb, vec3(0.2126, 0.7152, 0.0722));

  // Teal shadows + warm golden highlights (split-tone cinema grade)
  vec3 shadow_tint = vec3(0.82, 0.96, 1.14);
  vec3 highlight_tint = vec3(1.22, 1.02, 0.78);
  vec3 graded = src.rgb * mix(shadow_tint, highlight_tint, smoothstep(0.08, 0.85, luma));
  vec3 mixed_rgb = mix(src.rgb, graded, clamp(u_warmth, 0.0, 1.5));

  // Subtle aspect-aware optical vignette
  vec2 centered = (uv - vec2(0.5)) * vec2(u_aspect * 0.75, 1.0);
  float vig = 1.0 - clamp(u_vignette, 0.0, 1.0) * smoothstep(0.28, 0.92, length(centered));
  return vec4(mixed_rgb * vig, src.a);
}
