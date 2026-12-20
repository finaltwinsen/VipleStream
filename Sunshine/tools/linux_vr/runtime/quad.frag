#version 450
layout(set = 0, binding = 0) uniform sampler2D tex;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;

// 0 照原樣、1 alpha 當成 1（不透明）、2 先乘上 alpha。後兩個只有墊在投影層下面的平面層用（viple_xr_quads.h 的 pipe_blend）
layout(constant_id = 0) const int kAlpha = 0;

void main() {
  o_color = texture(tex, v_uv);
  if (kAlpha == 1) o_color.a = 1.0;
  else if (kAlpha == 2) o_color.rgb *= o_color.a;
}
