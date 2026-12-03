#version 450
// §VK2 — nearest blit of the compute upscale image. The image is already
// the swapchain size, so this pass does not filter.
layout(location = 0) in  vec2 vUV;
layout(location = 0) out vec4 outColor;
layout(set = 0, binding = 0) uniform sampler2D srcImg;

void main() {
    outColor = vec4(texture(srcImg, vUV).rgb, 1.0);
}
