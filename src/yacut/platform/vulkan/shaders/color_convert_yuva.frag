#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0) uniform sampler2D tex_y;
layout(set = 0, binding = 1) uniform sampler2D tex_u;
layout(set = 0, binding = 2) uniform sampler2D tex_v;
layout(set = 0, binding = 3) uniform sampler2D tex_a;

layout(push_constant) uniform ColorConvertPC {
  float y_offset;
  float y_scale;
  float r_v;
  float g_u;
  float g_v;
  float b_u;
  float chroma_scale;
  uint flags;
  vec4 gamut_row0;
  vec4 gamut_row1;
  vec4 gamut_row2;
} pc;

vec2 apply_orientation_uv(vec2 uv) {
  uint rot = pc.flags & 3u;
  vec2 src = uv;
  if (rot == 1u) {
    src = vec2(uv.y, 1.0 - uv.x);
  } else if (rot == 2u) {
    src = vec2(1.0 - uv.x, 1.0 - uv.y);
  } else if (rot == 3u) {
    src = vec2(1.0 - uv.y, uv.x);
  }
  if ((pc.flags & 4u) != 0u) {
    src.x = 1.0 - src.x;
  }
  return src;
}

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

vec3 convert_color_space(vec3 rgb) {
  rgb = clamp(rgb, 0.0, 1.0);
  uint src_tf = (pc.flags >> 4u) & 3u;
  uint dst_tf = (pc.flags >> 6u) & 3u;
  bool apply_gamut = (pc.flags & 8u) != 0u;
  if (!apply_gamut && src_tf == dst_tf) {
    return rgb;
  }
  vec3 lin = to_linear_rgb(rgb, src_tf);
  if (apply_gamut) {
    lin = vec3(dot(pc.gamut_row0.xyz, lin),
               dot(pc.gamut_row1.xyz, lin),
               dot(pc.gamut_row2.xyz, lin));
    lin = max(lin, vec3(0.0));
  }
  if (dst_tf == 0u) {
    return lin;
  }
  return from_linear_rgb(clamp(lin, 0.0, 1.0), dst_tf);
}

void main() {
  vec2 uv = apply_orientation_uv(v_uv);
  float y_raw = texture(tex_y, uv).r;
  float u_raw = texture(tex_u, uv).r;
  float v_raw = texture(tex_v, uv).r;
  float a = clamp(texture(tex_a, uv).r, 0.0, 1.0);
  float y = (y_raw - pc.y_offset) * pc.y_scale;
  float cb = (u_raw - (128.0 / 255.0)) * pc.chroma_scale;
  float cr = (v_raw - (128.0 / 255.0)) * pc.chroma_scale;
  vec3 rgb = vec3(y + pc.r_v * cr,
                  y + pc.g_u * cb + pc.g_v * cr,
                  y + pc.b_u * cb);
  rgb = convert_color_space(rgb);
  if ((pc.flags & 512u) != 0u) {
    rgb *= a;
  }
  out_color = vec4(rgb, a);
}
