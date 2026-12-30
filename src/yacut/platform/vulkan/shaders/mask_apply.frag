#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 1) uniform sampler2D u_content;
layout(set = 0, binding = 2) uniform sampler2D u_matte;

layout(push_constant) uniform MaskApplyPC {
  vec4 content_inv_mat;
  vec4 content_crop;
  vec2 content_translate;
  vec2 content_size;
  vec4 matte_inv_mat;
  vec4 matte_crop;
  vec2 matte_translate;
  vec2 matte_size;
  vec2 dst_size;
  float content_opacity;
  float matte_opacity;
  uint mode;
  uint flags;
  uvec2 pad;
} pc;

vec4 sample_mask_layer(sampler2D tex, vec2 dst_px, vec4 inv_mat, vec2 translate, vec2 src_size,
                       vec4 crop_rect, float opacity, bool valid, bool is_straight) {
  if (!valid || opacity <= 0.0) {
    return vec4(0.0);
  }
  vec2 d = dst_px - translate;
  vec2 src_px = vec2(inv_mat.x * d.x + inv_mat.y * d.y,
                     inv_mat.z * d.x + inv_mat.w * d.y);
  vec2 uv = src_px / src_size;
  if (uv.x < crop_rect.x || uv.x >= crop_rect.z ||
      uv.y < crop_rect.y || uv.y >= crop_rect.w) {
    return vec4(0.0);
  }
  vec4 c = texture(tex, uv);
  if (is_straight) {
    c.rgb *= clamp(c.a, 0.0, 1.0);
  }
  return c * clamp(opacity, 0.0, 1.0);
}

void main() {
  vec2 dst_px = v_uv * pc.dst_size;
  bool content_valid = (pc.flags & 1u) != 0u;
  bool content_straight = (pc.flags & 2u) != 0u;
  bool matte_valid = (pc.flags & 4u) != 0u;
  bool matte_straight = (pc.flags & 8u) != 0u;

  vec4 c = sample_mask_layer(u_content, dst_px, pc.content_inv_mat, pc.content_translate,
                             pc.content_size, pc.content_crop, pc.content_opacity, content_valid,
                             content_straight);
  vec4 m = sample_mask_layer(u_matte, dst_px, pc.matte_inv_mat, pc.matte_translate, pc.matte_size,
                             pc.matte_crop, pc.matte_opacity, matte_valid, matte_straight);

  float w = 0.0;
  if (pc.mode == 0u) {
    w = clamp(m.a, 0.0, 1.0);
  } else if (pc.mode == 1u) {
    w = 1.0 - clamp(m.a, 0.0, 1.0);
  } else if (pc.mode == 2u) {
    w = clamp(dot(m.rgb, vec3(0.2126, 0.7152, 0.0722)), 0.0, 1.0);
  } else {
    w = 1.0 - clamp(dot(m.rgb, vec3(0.2126, 0.7152, 0.0722)), 0.0, 1.0);
  }

  out_color = c * w;
}
