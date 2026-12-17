#version 460
#extension GL_ARB_shader_viewport_layer_array : enable
#extension GL_ARB_shader_draw_parameters : enable
// 一筆 draw 用 instance 同時畫兩眼。LAYERED：寫 gl_Layer 進兩層陣列（Unity single-pass instanced）；
// 否則畫進並排貼圖、用 ClipDistance 擋在自己那一半（Unreal instanced stereo）
layout(push_constant) uniform P { vec4 rect; vec4 color; vec4 arg; } p;
layout(location = 0) out vec2 world;
#ifndef LAYERED
out float gl_ClipDistance[1];
#endif
void main() {
  const vec2 c[6] = vec2[](vec2(-1, -1), vec2(1, -1), vec2(-1, 1), vec2(-1, 1), vec2(1, -1), vec2(1, 1));
  int e = gl_InstanceIndex & 1;
  vec2 q = c[gl_VertexIndex];
  float d = p.arg.y * float(e);
  vec2 pos;
  if (p.arg.z < 0.5) {
    pos = q;
    world = q + vec2(d, 0);
  } else {
    world = p.rect.xy + q * p.rect.zw;
    pos = world - vec2(d, 0);
  }
#ifdef LAYERED
  gl_Layer = e;
#else
  pos.x = pos.x * 0.5 + (e == 0 ? -0.5 : 0.5);
  gl_ClipDistance[0] = e == 0 ? -pos.x : pos.x;
#endif
  gl_Position = vec4(pos, 0, 1);
}
