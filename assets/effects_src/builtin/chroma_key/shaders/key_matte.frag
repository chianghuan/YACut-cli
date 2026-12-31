#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;
  float u_duration_sec;
  vec2  u_resolution;
  vec3  u_key_color;
  float u_similarity;
  float u_smoothness;
  float u_despill;
};

layout(set = 0, binding = 1) uniform sampler2D u_input;

float linear_to_srgb_ch(float c) {
  float v = max(c, 0.0);
  if (v <= 0.0031308) {
    return 12.92 * v;
  }
  return 1.055 * pow(v, 1.0 / 2.4) - 0.055;
}

vec3 linear_to_srgb(vec3 lin) {
  return vec3(
    linear_to_srgb_ch(lin.r),
    linear_to_srgb_ch(lin.g),
    linear_to_srgb_ch(lin.b)
  );
}

float srgb_to_linear_ch(float c) {
  float v = max(c, 0.0);
  if (v <= 0.04045) {
    return v / 12.92;
  }
  return pow((v + 0.055) / 1.055, 2.4);
}

vec3 srgb_to_linear(vec3 srgb) {
  return vec3(
    srgb_to_linear_ch(srgb.r),
    srgb_to_linear_ch(srgb.g),
    srgb_to_linear_ch(srgb.b)
  );
}

// Rec.709 RGB [0..1] -> (Y, Cb, Cr) with Cb, Cr in [-0.5, 0.5].
vec3 rgb_to_ycbcr709(vec3 rgb) {
  float y = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
  float cb = (rgb.b - y) / 1.8556;
  float cr = (rgb.r - y) / 1.5748;
  return vec3(y, cb, cr);
}

vec3 ycbcr709_to_rgb(vec3 ycc) {
  float r = ycc.x + 1.5748 * ycc.z;
  float b = ycc.x + 1.8556 * ycc.y;
  float g = (ycc.x - 0.2126 * r - 0.0722 * b) / 0.7152;
  return vec3(r, g, b);
}

void main() {
  vec4 src = texture(u_input, v_uv);
  float orig_a = clamp(src.a, 0.0, 1.0);
  if (orig_a <= 1e-5) {
    out_color = vec4(0.0);
    return;
  }

  // Unpremultiply linear working RGB (preserving HDR highlights > 1.0).
  vec3 lin_rgb = max(src.rgb / orig_a, vec3(0.0));
  vec3 sdr_lin = min(lin_rgb, vec3(1.0));
  vec3 hdr_excess = max(lin_rgb - vec3(1.0), vec3(0.0));

  // Evaluate perceptual chroma distance in Rec.709 sRGB YCbCr space.
  vec3 srgb_px = linear_to_srgb(sdr_lin);
  vec3 key_srgb = clamp(u_key_color, vec3(0.0), vec3(1.0));

  vec3 px_ycc = rgb_to_ycbcr709(srgb_px);
  vec3 key_ycc = rgb_to_ycbcr709(key_srgb);

  float chroma_dist = length(px_ycc.yz - key_ycc.yz);
  float sim = clamp(u_similarity, 0.01, 1.0);
  float sm = max(clamp(u_smoothness, 0.0, 0.5), 1e-4);
  float key_alpha = smoothstep(sim, sim + sm, chroma_dist);

  // Luminance-preserving despill along the key chroma direction.
  float despill_amt = clamp(u_despill, 0.0, 1.0);
  vec3 out_lin = lin_rgb;
  float key_chroma_len = length(key_ycc.yz);
  if (despill_amt > 1e-4 && key_chroma_len > 1e-4) {
    vec2 key_dir = key_ycc.yz / key_chroma_len;
    float proj = dot(px_ycc.yz, key_dir);
    if (proj > 0.0) {
      vec2 despilled_cbcr = px_ycc.yz - key_dir * (proj * despill_amt);
      vec3 despilled_srgb = clamp(ycbcr709_to_rgb(vec3(px_ycc.x, despilled_cbcr)), vec3(0.0), vec3(1.0));
      out_lin = srgb_to_linear(despilled_srgb) + hdr_excess;
    }
  }

  // Pass unpremultiplied despilled linear RGB + combined matte alpha to edge_refine.
  out_color = vec4(max(out_lin, vec3(0.0)), orig_a * key_alpha);
}
