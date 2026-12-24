// The quick menu's shapes and glyphs (ui.vert, gfx/overlay.c): a signed distance to the shape's edge (negative
// inside), or the glyph's distance field from the font atlas (overlay_lato.h, 0.5 on the outline, FONT_SPREAD atlas
// pixels to 0 and 1), turned into coverage with an antialiased or soft edge; the colour from the gradient. Blended
// over the screen with src alpha, one minus src alpha.
#version 450

layout(set = 0, binding = 0) uniform sampler2D font;

layout(location = 0) in vec2 i_uv;
layout(location = 1) in vec4 i_c0;
layout(location = 2) in vec4 i_c1;
layout(location = 3) in vec2 i_local;
layout(location = 4) flat in vec4 i_p;      // mode, radius, stroke, softness
layout(location = 5) flat in vec4 i_size;   // width, height, gradient

layout(location = 0) out vec4 o_color;

const float SPREAD = 6.0;   // overlay_lato.h FONT_SPREAD

float sd_round_box(vec2 p, vec2 h, float r) {
    r = min(r, min(h.x, h.y));
    vec2 q = abs(p) - (h - vec2(r));
    return length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - r;
}

// iq's rhombus (half diagonals b)
float ndot(vec2 a, vec2 b) { return a.x * b.x - a.y * b.y; }
float sd_rhombus(vec2 p, vec2 b) {
    p = abs(p);
    float h = clamp(ndot(b - 2.0 * p, b) / dot(b, b), -1.0, 1.0);
    float d = length(p - 0.5 * b * vec2(1.0 - h, 1.0 + h));
    return d * sign(p.x * b.y + p.y * b.x - b.x * b.y);
}

// iq's isosceles triangle: apex at the origin, base at y = q.y (screen y down: pointing up), half base q.x
float sd_triangle(vec2 p, vec2 q) {
    p.x = abs(p.x);
    vec2 a = p - q * clamp(dot(p, q) / dot(q, q), 0.0, 1.0);
    vec2 b = p - q * vec2(clamp(p.x / q.x, 0.0, 1.0), 1.0);
    float s = -sign(q.y);
    vec2 d = min(vec2(dot(a, a), s * (p.x * q.y - p.y * q.x)), vec2(dot(b, b), s * (p.y - q.y)));
    return -sqrt(d.x) * sign(d.y);
}

void main() {
    int mode = int(i_p.x + 0.5);
    vec2 size = i_size.xy;
    float soft = max(i_p.w, 1.0);
    float a;
    if (mode == 1) {
        // the glyph: distance in screen pixels (positive inside), plus the weight
        float d = (textureLod(font, i_uv, 0.0).r - 0.5) * 2.0 * SPREAD * i_p.y + i_p.z;
        a = i_p.w > 1.0 ? pow(clamp(1.0 + d / i_p.w, 0.0, 1.0), 2.0) : clamp(d + 0.5, 0.0, 1.0);
    } else {
        vec2 p = i_local - 0.5 * size;
        float d;
        if (mode == 2) d = sd_rhombus(p, 0.5 * size);
        else if (mode == 3) d = sd_triangle(vec2(p.x, i_local.y), vec2(0.5 * size.x, size.y));
        else d = sd_round_box(p, 0.5 * size, i_p.y);
        if (i_p.z > 0.0) d = abs(d + 0.5 * i_p.z) - 0.5 * i_p.z;   // an outline of that width, inside the edge
        a = clamp(0.5 - d / soft, 0.0, 1.0);
    }
    float t = 0.0;
    int g = int(i_size.z + 0.5);
    if (g == 1) t = clamp(i_local.x / size.x, 0.0, 1.0);
    else if (g == 2) t = clamp(i_local.y / size.y, 0.0, 1.0);
    else if (g == 3) t = clamp(length((i_local - 0.5 * size) / (0.5 * size)), 0.0, 1.0);
    vec4 c = mix(i_c0, i_c1, t);
    o_color = vec4(c.rgb, c.a * a);
}
