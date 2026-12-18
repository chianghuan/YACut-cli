#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0) uniform sampler2D tex;

layout(push_constant) uniform ComposePC {
  vec4 col0;
  vec4 col1;
  vec4 col2;
  vec4 col3;
  vec2 src_size;
  vec2 dst_size;
  float opacity;
  uint multiply_mode;
  uint src_is_straight;
  uint pad1;
  vec4 crop_rect;
} pc;

void main() {
  vec4 c = texture(tex, v_uv);
  if (pc.src_is_straight != 0u) {
    c.rgb *= clamp(c.a, 0.0, 1.0);
  }
  float op = clamp(pc.opacity, 0.0, 1.0);
  c *= op;
  if (pc.multiply_mode != 0u) {
    float a = clamp(c.a, 0.0, 1.0);
    out_color = vec4(c.rgb + vec3(1.0 - a), a);
    return;
  }
  out_color = c;
}
