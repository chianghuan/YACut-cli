#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0) uniform sampler2D tex;
layout(set = 0, binding = 1) uniform sampler3D display_lut;

layout(push_constant) uniform PresentPC {
  vec4 rect_norm;
  uint apply_gamut;  // 0 = 直通, 1 = 3x3 线性光矩阵, 2 = 完整 ICC/EDID 3D LUT
  uint is_overlay;
  float lut_size;
  uint src_is_linear; // 1 = 输入为线性工作空间 (rgba16f)
  vec4 gamut_row0;
  vec4 gamut_row1;
  vec4 gamut_row2;
} pc;

float srgb_to_linear_ch(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v <= 0.04045) ? (v / 12.92) : pow((v + 0.055) / 1.055, 2.4);
}

float linear_to_srgb_ch(float v) {
  v = clamp(v, 0.0, 1.0);
  return (v <= 0.0031308) ? (v * 12.92) : (1.055 * pow(v, 1.0 / 2.4) - 0.055);
}

// 零均值三角分布抖动（Triangular PDF Dithering，幅度 ±1/255），消除 8-bit 色彩转换后的暗部色带。
float dither_tpdf(vec2 frag_xy) {
  float r1 = fract(sin(dot(frag_xy, vec2(12.9898, 78.233))) * 43758.5453);
  float r2 = fract(sin(dot(frag_xy + vec2(37.2, 17.1), vec2(12.9898, 78.233))) * 43758.5453);
  return (r1 - r2) / 255.0;
}

void main() {
  vec4 c = texture(tex, v_uv);
  if (pc.is_overlay != 0u) {
    out_color = c;
    return;
  }
  vec3 rgb = c.rgb;
  if (pc.apply_gamut == 1u) {
    vec3 lin = (pc.src_is_linear != 0u)
                   ? max(rgb, vec3(0.0))
                   : vec3(srgb_to_linear_ch(rgb.r), srgb_to_linear_ch(rgb.g), srgb_to_linear_ch(rgb.b));
    vec3 mapped = vec3(dot(pc.gamut_row0.xyz, lin),
                       dot(pc.gamut_row1.xyz, lin),
                       dot(pc.gamut_row2.xyz, lin));
    mapped = clamp(mapped, 0.0, 1.0);
    rgb = vec3(linear_to_srgb_ch(mapped.r),
               linear_to_srgb_ch(mapped.g),
               linear_to_srgb_ch(mapped.b));
  } else {
    if (pc.src_is_linear != 0u) {
      rgb = vec3(linear_to_srgb_ch(rgb.r), linear_to_srgb_ch(rgb.g), linear_to_srgb_ch(rgb.b));
    } else {
      rgb = clamp(rgb, 0.0, 1.0);
    }
    if (pc.apply_gamut == 2u && pc.lut_size > 1.0) {
      vec3 uvw = (rgb * (pc.lut_size - 1.0) + 0.5) / pc.lut_size;
      rgb = clamp(texture(display_lut, uvw).rgb, 0.0, 1.0);
    }
  }
  rgb = clamp(rgb + vec3(dither_tpdf(gl_FragCoord.xy)), 0.0, 1.0);
  out_color = vec4(rgb, 1.0);
}
