#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0) uniform sampler2D src_tex;
layout(set = 0, binding = 1) uniform sampler2D dst_tex;

layout(push_constant) uniform ComposeBlendPC {
  vec4 inv_mat;     // [inv00, inv01, inv10, inv11]
  vec2 translate;   // [tx, ty]
  vec2 src_size;
  vec2 dst_size;
  float opacity;
  uint blend_mode;       // 0 = overlay, 1 = soft_light
  uint src_is_straight;  // 0 = premultiplied, 1 = straight
  uint is_linear;        // 0 = SDR [0,1], 1 = linear working space (Linear->sRGB->Blend->Linear)
  vec2 pad0;
  vec4 crop_rect;        // [u0, v0, u1, v1]
} pc;

vec3 linear_to_srgb(vec3 c) {
  vec3 v = clamp(c, 0.0, 1.0);
  vec3 lo = v * 12.92;
  vec3 hi = 1.055 * pow(max(v, vec3(1e-7)), vec3(1.0 / 2.4)) - 0.055;
  return mix(hi, lo, lessThanEqual(v, vec3(0.0031308)));
}

vec3 srgb_to_linear(vec3 c) {
  vec3 v = clamp(c, 0.0, 1.0);
  vec3 lo = v / 12.92;
  vec3 hi = pow((v + 0.055) / 1.055, vec3(2.4));
  return mix(hi, lo, lessThanEqual(v, vec3(0.04045)));
}

float overlay_ch(float b, float s) {
  return (b <= 0.5) ? (2.0 * b * s) : (1.0 - 2.0 * (1.0 - b) * (1.0 - s));
}

float soft_light_ch(float b, float s) {
  if (s <= 0.5) {
    return b - (1.0 - 2.0 * s) * b * (1.0 - b);
  }
  float d = (b <= 0.25) ? (((16.0 * b - 12.0) * b + 4.0) * b) : sqrt(max(b, 0.0));
  return b + (2.0 * s - 1.0) * (d - b);
}

void main() {
  vec4 dst = texture(dst_tex, v_uv);

  vec2 dst_px = v_uv * pc.dst_size;
  vec2 d = dst_px - pc.translate;
  vec2 src_px = vec2(pc.inv_mat.x * d.x + pc.inv_mat.y * d.y,
                     pc.inv_mat.z * d.x + pc.inv_mat.w * d.y);
  vec2 src_uv = src_px / pc.src_size;
  if (src_uv.x < pc.crop_rect.x || src_uv.x > pc.crop_rect.z ||
      src_uv.y < pc.crop_rect.y || src_uv.y > pc.crop_rect.w) {
    out_color = dst;
    return;
  }

  vec4 src = texture(src_tex, src_uv);
  if (pc.src_is_straight != 0u) {
    src.rgb *= clamp(src.a, 0.0, 1.0);
  }
  float op = clamp(pc.opacity, 0.0, 1.0);
  src *= op;

  float sa = clamp(src.a, 0.0, 1.0);
  float da = clamp(dst.a, 0.0, 1.0);
  if (sa <= 1e-6) {
    out_color = dst;
    return;
  }

  vec3 cs = src.rgb / sa;
  vec3 cd = (da > 1e-6) ? (dst.rgb / da) : vec3(0.0);

  vec3 sb = clamp(cd, 0.0, 1.0);
  vec3 ss = clamp(cs, 0.0, 1.0);
  if (pc.is_linear != 0u) {
    sb = linear_to_srgb(sb);
    ss = linear_to_srgb(ss);
  }

  vec3 blended;
  if (pc.blend_mode == 0u) {
    blended = vec3(overlay_ch(sb.r, ss.r), overlay_ch(sb.g, ss.g), overlay_ch(sb.b, ss.b));
  } else {
    blended = vec3(soft_light_ch(sb.r, ss.r), soft_light_ch(sb.g, ss.g), soft_light_ch(sb.b, ss.b));
  }

  if (pc.is_linear != 0u) {
    blended = srgb_to_linear(blended);
  }

  vec3 out_rgb = sa * da * blended + (1.0 - da) * src.rgb + (1.0 - sa) * dst.rgb;
  float out_a = sa + da * (1.0 - sa);
  out_color = vec4(out_rgb, out_a);
}
