#version 450
// Debug fragment shader of the FF Resonance Vulkan back end: one flat colour per game program (vk_backend.c).
layout(location = 0) out vec4 o;
layout(push_constant) uniform PC { vec4 color; vec2 rt_size; uint mode; uint pad; } pc;
void main() { o = pc.color; }
