#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2  u_resolution;
  float u_edge_erode;
  float u_feather;
};

layout(set = 0, binding = 1) uniform sampler2D u_matte;

float sample_alpha(vec2 uv) {
  return clamp(texture(u_matte, clamp(uv, vec2(0.0), vec2(1.0))).a, 0.0, 1.0);
}

// 9-tap circular morphological erosion (erode_px > 0) or dilation (erode_px < 0).
float sample_morph_alpha(vec2 uv, float erode_px, vec2 texel) {
  float center_a = sample_alpha(uv);
  float r = abs(erode_px);
  if (r <= 1e-3) {
    return center_a;
  }

  bool is_erode = (erode_px > 0.0);
  float extreme_a = center_a;
  float diag = 0.70710678;

  // Cardinal and diagonal directions at radius r (fractional blend for smooth sub-pixel control).
  vec2 dirs[8] = vec2[8](
    vec2( 1.0,  0.0),
    vec2(-1.0,  0.0),
    vec2( 0.0,  1.0),
    vec2( 0.0, -1.0),
    vec2( diag,  diag),
    vec2(-diag,  diag),
    vec2( diag, -diag),
    vec2(-diag, -diag)
  );

  float outer_r = max(r, 1.0);
  float inner_r = outer_r * 0.5;
  for (int i = 0; i < 8; ++i) {
    float a_out = sample_alpha(uv + dirs[i] * outer_r * texel);
    float a_in  = sample_alpha(uv + dirs[i] * inner_r * texel);
    if (is_erode) {
      extreme_a = min(extreme_a, min(a_out, a_in));
    } else {
      extreme_a = max(extreme_a, max(a_out, a_in));
    }
  }

  float blend = clamp(r, 0.0, 1.0);
  return mix(center_a, extreme_a, blend);
}

void main() {
  vec4 center = texture(u_matte, v_uv);
  vec3 lin_rgb = max(center.rgb, vec3(0.0));
  float erode_px = clamp(u_edge_erode, -4.0, 4.0);
  float feather_px = clamp(u_feather, 0.0, 4.0);

  if (abs(erode_px) <= 1e-3 && feather_px <= 1e-3) {
    float a = clamp(center.a, 0.0, 1.0);
    out_color = vec4(lin_rgb * a, a);
    return;
  }

  vec2 texel = 1.0 / max(u_resolution, vec2(1.0));
  float final_a = 0.0;

  if (feather_px <= 1e-3) {
    final_a = sample_morph_alpha(v_uv, erode_px, texel);
  } else {
    // 9-tap Gaussian feather over the (optionally eroded/dilated) alpha matte.
    float sigma = max(feather_px * 0.5, 0.35);
    float inv_2sigma2 = 1.0 / (2.0 * sigma * sigma);
    float step_r = feather_px * 0.65;

    float acc = 0.0;
    float wsum = 0.0;
    for (int dy = -1; dy <= 1; ++dy) {
      for (int dx = -1; dx <= 1; ++dx) {
        vec2 off_px = vec2(float(dx), float(dy)) * step_r;
        float d2 = dot(off_px, off_px);
        float w = exp(-d2 * inv_2sigma2);
        vec2 suv = v_uv + off_px * texel;
        float sa = (abs(erode_px) > 1e-3)
            ? sample_morph_alpha(suv, erode_px, texel)
            : sample_alpha(suv);
        acc += sa * w;
        wsum += w;
      }
    }
    final_a = acc / max(wsum, 1e-5);
  }

  final_a = clamp(final_a, 0.0, 1.0);
  // Output LINEAR PREMULTIPLIED ALPHA.
  out_color = vec4(lin_rgb * final_a, final_a);
}
