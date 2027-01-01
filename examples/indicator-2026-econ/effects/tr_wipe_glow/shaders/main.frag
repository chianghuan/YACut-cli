vec4 effect_main(vec2 uv) {
  vec4 a = texture(u_tex_a, uv);
  vec4 b = texture(u_tex_b, uv);
  float p = clamp(u_progress, 0.0, 1.0);
  float soft = max(u_softness, 0.02);
  float edge = mix(-soft, 1.0 + soft, p);
  float m = smoothstep(edge - soft, edge + soft, uv.x);
  float beam = exp(-pow((uv.x - edge) / (soft * 0.45), 2.0)) * sin(p * 3.14159265);
  vec4 col = mix(b, a, m);
  col.rgb += vec3(0.10, 0.45, 0.72) * beam * 0.42 * max(col.a, 0.35);
  return col;
}
