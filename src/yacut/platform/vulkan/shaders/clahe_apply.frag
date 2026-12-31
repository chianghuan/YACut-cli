#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0) uniform sampler2D tex_src;
layout(set = 0, binding = 1) uniform sampler2D tex_cdf;

layout(push_constant) uniform ClahePC {
  uint width;
  uint height;
  uint tiles_x;
  uint tiles_y;
  float clip_limit;
  float strength;
  float global_blend;
  uint src_transfer;
  uint dst_transfer;
  uint pad0;
  uint pad1;
  uint pad2;
} pc;

float srgb_to_linear_ch(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v <= 0.04045) ? (v / 12.92) : pow((v + 0.055) / 1.055, 2.4);
}

float linear_to_srgb_ch(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v <= 0.0031308) ? (v * 12.92) : (1.055 * pow(v, 1.0 / 2.4) - 0.055);
}

float bt709_to_linear_ch(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v < 0.081) ? (v / 4.5) : pow((v + 0.099) / 1.099, 1.0 / 0.45);
}

float linear_to_bt709_ch(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v < 0.018) ? (v * 4.5) : (1.099 * pow(v, 0.45) - 0.099);
}

vec3 to_linear_rgb(vec3 c, uint code) {
  if (code == 0u) return c;
  if (code == 2u) return vec3(srgb_to_linear_ch(c.r), srgb_to_linear_ch(c.g), srgb_to_linear_ch(c.b));
  return vec3(bt709_to_linear_ch(c.r), bt709_to_linear_ch(c.g), bt709_to_linear_ch(c.b));
}

vec3 from_linear_rgb(vec3 c, uint code) {
  if (code == 0u) return c;
  if (code == 2u) return vec3(linear_to_srgb_ch(c.r), linear_to_srgb_ch(c.g), linear_to_srgb_ch(c.b));
  return vec3(linear_to_bt709_ch(c.r), linear_to_bt709_ch(c.g), linear_to_bt709_ch(c.b));
}

float acescct_encode_ch(float lin) {
  float x = max(lin, 0.0);
  if (x <= 0.0078125) {
    return 10.5402377416545 * x + 0.0729055341958355;
  }
  return (log2(x) + 9.72) / 17.52;
}

float acescct_decode_ch(float cct) {
  if (cct <= 0.155251141552511) {
    return max((cct - 0.0729055341958355) / 10.5402377416545, 0.0);
  }
  return exp2(min(cct, 1.05) * 17.52 - 9.72);
}

float sample_cdf(uint tile_idx, float log_l) {
  float pos = clamp(log_l, 0.0, 1.0) * 128.0 - 0.5;
  int b0 = clamp(int(floor(pos)), 0, 127);
  int b1 = min(b0 + 1, 127);
  float frac = clamp(pos - float(b0), 0.0, 1.0);
  float v0 = texelFetch(tex_cdf, ivec2(b0, int(tile_idx)), 0).r;
  float v1 = texelFetch(tex_cdf, ivec2(b1, int(tile_idx)), 0).r;
  return mix(v0, v1, frac);
}

void main() {
  vec4 src = texture(tex_src, v_uv);
  float alpha = clamp(src.a, 0.0, 1.0);
  if (alpha <= 1e-5) {
    out_color = vec4(0.0);
    return;
  }

  vec3 unpremult = max(src.rgb / alpha, vec3(0.0));
  vec3 orig_lin = (pc.src_transfer == 0u) ? unpremult : to_linear_rgb(unpremult, pc.src_transfer);
  float luma = max(0.2126 * orig_lin.r + 0.7152 * orig_lin.g + 0.0722 * orig_lin.b, 0.0);
  float log_l = clamp(acescct_encode_ch(luma), 0.0, 1.0);

  int max_tx = int(pc.tiles_x) - 1;
  int max_ty = int(pc.tiles_y) - 1;
  float gx = v_uv.x * float(pc.tiles_x) - 0.5;
  float gy = v_uv.y * float(pc.tiles_y) - 0.5;
  int x0 = clamp(int(floor(gx)), 0, max_tx);
  int x1 = min(x0 + 1, max_tx);
  int y0 = clamp(int(floor(gy)), 0, max_ty);
  int y1 = min(y0 + 1, max_ty);
  float fx = clamp(gx - float(x0), 0.0, 1.0);
  float fy = clamp(gy - float(y0), 0.0, 1.0);

  uint t00 = uint(y0) * pc.tiles_x + uint(x0);
  uint t10 = uint(y0) * pc.tiles_x + uint(x1);
  uint t01 = uint(y1) * pc.tiles_x + uint(x0);
  uint t11 = uint(y1) * pc.tiles_x + uint(x1);

  float c00 = sample_cdf(t00, log_l);
  float c10 = sample_cdf(t10, log_l);
  float c01 = sample_cdf(t01, log_l);
  float c11 = sample_cdf(t11, log_l);
  float log_out = mix(mix(c00, c10, fx), mix(c01, c11, fx), fy);

  float luma_out = acescct_decode_ch(log_out);
  float gain = (luma > 1e-5) ? clamp(luma_out / luma, 0.25, 4.0) : 1.0;
  vec3 final_lin = max(mix(orig_lin, orig_lin * gain, clamp(pc.strength, 0.0, 1.0)), vec3(0.0));
  vec3 out_rgb = (pc.dst_transfer == 0u)
                     ? final_lin
                     : from_linear_rgb(clamp(final_lin, vec3(0.0), vec3(1.0)), pc.dst_transfer);
  out_color = vec4(out_rgb * alpha, alpha);
}
