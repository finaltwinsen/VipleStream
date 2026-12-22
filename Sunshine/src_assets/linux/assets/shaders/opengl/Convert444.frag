#version 300 es

#ifdef GL_ES
precision lowp float;
#endif

uniform sampler2D image;
uniform int chroma_plane;  // 0 = U、1 = V

layout(shared) uniform ColorMatrix {
  vec4 color_vec_y;
  vec4 color_vec_u;
  vec4 color_vec_v;
  vec2 range_y;
  vec2 range_uv;
};

in vec2 tex;
layout(location = 0) out float color;

void main() {
  vec3 rgb = texture(image, tex).rgb;
  float c = chroma_plane == 0 ? dot(color_vec_u.xyz, rgb) + color_vec_u.w
                              : dot(color_vec_v.xyz, rgb) + color_vec_v.w;
  color = c * range_uv.x + range_uv.y;
}
