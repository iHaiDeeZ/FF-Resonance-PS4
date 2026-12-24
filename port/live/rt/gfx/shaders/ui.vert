// The quick menu, the frame counter and the toast (gfx/overlay.c): one instanced 4-vertex strip per shape or glyph,
// in screen pixels. Per instance (64 bytes, overlay.c Inst):
//   rect    x, y, width, height of the shape before rotation (a glyph: its atlas cell on the screen)
//   uv      the glyph's atlas rectangle (normalized)
//   c0, c1  colours (RGBA8): a gradient from c0 to c1, or c0 alone
//   p       mode (0 rounded rectangle, 1 glyph, 2 rhombus, 3 triangle with its apex up), corner radius (a glyph: screen
//           pixels per atlas pixel), stroke (0: filled; a glyph: extra weight in pixels), rotation (radians, about
//           the centre)
//   q       softness in pixels (1: a plain antialiased edge; more: a blurred edge, a glow for a glyph), gradient
//           (0 none, 1 left to right, 2 top to bottom, 3 centre to edge)
#version 450

layout(location = 0) in vec4 i_rect;
layout(location = 1) in vec4 i_uv;
layout(location = 2) in vec4 i_c0;
layout(location = 3) in vec4 i_c1;
layout(location = 4) in vec4 i_p;
layout(location = 5) in vec2 i_q;

layout(push_constant) uniform Params {
    vec2 scale;   // 2 / screen size
} pc;

layout(location = 0) out vec2 o_uv;
layout(location = 1) out vec4 o_c0;
layout(location = 2) out vec4 o_c1;
layout(location = 3) out vec2 o_local;           // pixels from the shape's top left (unrotated)
layout(location = 4) flat out vec4 o_p;          // mode, radius, stroke, softness
layout(location = 5) flat out vec4 o_size;       // width, height, gradient, 0

void main() {
    vec2 c = vec2(float(gl_VertexIndex & 1), float(gl_VertexIndex >> 1));
    vec2 size = i_rect.zw;
    // shapes get a margin for their soft edge; a glyph's cell already has one
    float e = i_p.x > 0.5 && i_p.x < 1.5 ? 0.0 : max(i_q.x, 1.0) + 1.0;
    vec2 local = c * (size + 2.0 * e) - e;
    vec2 d = local - 0.5 * size;
    float s = sin(i_p.w), k = cos(i_p.w);
    vec2 p = i_rect.xy + 0.5 * size + vec2(k * d.x - s * d.y, s * d.x + k * d.y);
    gl_Position = vec4(p * pc.scale - 1.0, 0.0, 1.0);
    o_uv = mix(i_uv.xy, i_uv.zw, c);
    o_c0 = i_c0;
    o_c1 = i_c1;
    o_local = local;
    o_p = vec4(i_p.xyz, i_q.x);
    o_size = vec4(size, i_q.y, 0.0);
}
