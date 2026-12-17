#version 460
#extension GL_EXT_multiview : enable
// §DUAL-VERIFY 測試程式的場景：一面牆＋幾塊看板。同一個世界座標，右眼往左移 disp（NDC）
layout(push_constant) uniform P { vec4 rect; vec4 color; vec4 arg; } p;  // arg：x＝眼別（<0＝看 gl_ViewIndex）、y＝disp、z＝種類
layout(location = 0) out vec2 world;
void main() {
  const vec2 c[6] = vec2[](vec2(-1, -1), vec2(1, -1), vec2(-1, 1), vec2(-1, 1), vec2(1, -1), vec2(1, 1));
  float eye = p.arg.x < 0.0 ? float(gl_ViewIndex) : p.arg.x;
  vec2 q = c[gl_VertexIndex];
  float d = p.arg.y * eye;
  if (p.arg.z < 0.5) {  // 牆：蓋滿，圖案跟著世界走
    gl_Position = vec4(q, 0, 1);
    world = q + vec2(d, 0);
  } else {
    vec2 w = p.rect.xy + q * p.rect.zw;
    gl_Position = vec4(w - vec2(d, 0), 0, 1);
    world = w;
  }
}
