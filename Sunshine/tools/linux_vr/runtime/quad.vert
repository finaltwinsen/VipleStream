#version 450
// §LINUX-VR 把 OpenXR 的 quad layer（UEVR 的遊戲介面、UEVR 選單）畫到眼圖上。
// 四個頂點由 gl_VertexIndex 產生（triangle strip）；mvp 已含 quad 的大小與姿態、眼睛的 view 與投影。
layout(push_constant, row_major) uniform Push {
  mat4 mvp;
  vec4 uv;  // xy = 起點、zw = 範圍（0–1）
} pc;

layout(location = 0) out vec2 v_uv;

void main() {
  vec2 p = vec2(float(gl_VertexIndex & 1), float(gl_VertexIndex >> 1));  // (0,0) (1,0) (0,1) (1,1)
  v_uv = pc.uv.xy + vec2(p.x, 1.0 - p.y) * pc.uv.zw;                      // 影像第 0 列在上，quad 的 +y 也在上
  gl_Position = pc.mvp * vec4(p.x - 0.5, p.y - 0.5, 0.0, 1.0);
}
