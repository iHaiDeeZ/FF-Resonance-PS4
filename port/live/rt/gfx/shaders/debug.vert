#version 450
// Debug vertex shader of the FF Resonance Vulkan back end (vk_backend.c): stands in for every game vertex shader until
// the Maxwell translator runs. Attribute 0 of the draw is taken as a clip-space position (xy), which is right for
// full-screen and screen-space passes and arbitrary for the rest; pc.mode bit 0 instead maps xy from pixels of the
// render target (pc.rt_size) to clip space.
layout(location = 0) in vec4 pos;
layout(push_constant) uniform PC { vec4 color; vec2 rt_size; uint mode; uint pad; } pc;
void main() {
    vec2 p = pos.xy;
    if ((pc.mode & 1u) != 0u) p = p / pc.rt_size * 2.0 - 1.0;
    gl_Position = vec4(p, 0.5, 1.0);
    gl_PointSize = 1.0;
}
