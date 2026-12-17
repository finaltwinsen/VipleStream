#version 460
layout(push_constant) uniform P { vec4 rect; vec4 color; vec4 arg; } p;
layout(location = 0) in vec2 world;
layout(location = 0) out vec4 o;
uint h(uvec2 v) { uint n = v.x * 374761393u + v.y * 668265263u; n = (n ^ (n >> 13)) * 1274126177u; return n ^ (n >> 16); }
void main() {
  float cell = p.arg.z < 0.5 ? 24.0 : 10.0;
  uint n = h(uvec2(ivec2(floor(world * cell)) + 1000));
  float a = float(n & 255u) / 255.0, b = float((n >> 8) & 255u) / 255.0;
  o = vec4(p.color.rgb * (0.25 + 0.75 * vec3(a, b, 1.0 - a)), 1.0);
}
