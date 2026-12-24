// The quick menu's, the frame counter's and the "Settings saved" note's pictures: overlay_ui.h. Shapes are signed
// distance functions (rounded rectangles, rhombi, triangles; filled, outlined, blurred, gradients, rotated) and glyphs
// of a signed distance field atlas of Lato Regular and Black (overlay_lato.h, fonts/make_font.py), sharp at any size,
// with a soft glow from the same texels; shaders/ui.vert/frag draw them (overlay.c).
//
// The look follows Final Fantasy Resonance's own interface (its battle commands, its dialogs): deep navy and teal
// translucent panels, thin light-cyan borders with diamond ornaments, a light-blue gradient bar with a double diamond
// cursor on the selected row, white text with a soft glow, gold values; the crystal in the title is drawn here (no
// art of the game is used). The layout: a side panel sliding in from the
// left, tabs between L1 and R1, the selected row's description and a NEXT START tag, the DS4's buttons in the hints;
// sizes on a 720-line canvas scaled to the screen (u). No Vulkan and no runtime here: a test can rasterize the shapes.
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "overlay_lato.h"
#include "overlay_ui.h"

enum { M_BOX, M_GLYPH, M_RHOMBUS, M_TRIANGLE };
enum { G_NONE, G_RIGHT, G_DOWN, G_RADIAL };
enum { POS_TL, POS_TR, POS_BL, POS_BR };

// ---- the frame's shapes
static struct {
    OvInst *q;
    uint32_t n, max;
    int overflow;
} B;

static uint32_t rgba(int r, int g, int b, int a) { return (uint32_t)r | (uint32_t)g << 8 | (uint32_t)b << 16 | (uint32_t)a << 24; }

// c with its alpha times f
static uint32_t fade(uint32_t c, float f) {
    f = f < 0.f ? 0.f : f > 1.f ? 1.f : f;
    return (c & 0xffffffu) | (uint32_t)((float)(c >> 24) * f + 0.5f) << 24;
}

static OvInst *push(void) {
    if (B.n < B.max) return &B.q[B.n++];
    B.overflow = 1;
    return NULL;
}

static void shape(int mode, float x, float y, float w, float h, float radius, uint32_t c0, uint32_t c1, int grad,
                  float stroke, float soft, float angle) {
    if (w <= 0.f || h <= 0.f || ((c0 >> 24) == 0 && (c1 >> 24) == 0)) return;
    OvInst *i = push();
    if (i) *i = (OvInst){{x, y, w, h}, {0, 0, 0, 0}, c0, c1, (float)mode, radius, stroke, angle, soft, (float)grad};
}

static void box(float x, float y, float w, float h, float r, uint32_t c) { shape(M_BOX, x, y, w, h, r, c, c, G_NONE, 0, 0, 0); }
static void box_grad(float x, float y, float w, float h, float r, uint32_t c0, uint32_t c1, int grad) {
    shape(M_BOX, x, y, w, h, r, c0, c1, grad, 0, 0, 0);
}
static void outline(float x, float y, float w, float h, float r, float t, uint32_t c) {
    shape(M_BOX, x, y, w, h, r, c, c, G_NONE, t, 0, 0);
}
// a rhombus centred at (cx, cy), w x h
static void rhombus(float cx, float cy, float w, float h, uint32_t c0, uint32_t c1, int grad, float stroke, float soft) {
    shape(M_RHOMBUS, cx - w / 2, cy - h / 2, w, h, 0, c0, c1, grad, stroke, soft, 0);
}
// a triangle centred at (cx, cy), pointing at angle (0: up, pi/2: right)
static void triangle(float cx, float cy, float w, float h, float angle, uint32_t c) {
    shape(M_TRIANGLE, cx - w / 2, cy - h / 2, w, h, 0, c, c, G_NONE, 0, 0, angle);
}
// a line from (x0, y0) to (x1, y1), t thick
static void segment(float x0, float y0, float x1, float y1, float t, uint32_t c) {
    float dx = x1 - x0, dy = y1 - y0, len = sqrtf(dx * dx + dy * dy);
    if (len < 0.01f) return;
    shape(M_BOX, (x0 + x1 - len) / 2, (y0 + y1 - t) / 2, len, t, t / 2, c, c, G_NONE, 0, 0, atan2f(dy, dx));
}
// a horizontal rule that fades out at both ends, a small diamond in its middle when `gem`
static void rule(float x, float y, float w, float t, uint32_t c, int gem) {
    box_grad(x, y, w / 2, t, 0, fade(c, 0.f), c, G_RIGHT);
    box_grad(x + w / 2, y, w / 2, t, 0, c, fade(c, 0.f), G_RIGHT);
    if (gem) rhombus(x + w / 2, y + t / 2, t * 6, t * 8, c, c, G_NONE, 0, 0);
}

// ---- text
static int glyph_index(uint32_t cp) {
    if (cp >= 32 && cp <= 126) return (int)cp - 32;
    for (int i = 95; i < FONT_NCODES; i++)
        if (overlay_font_codes[i] == cp) return i;
    return '?' - 32;
}

static uint32_t utf8_next(const char **s) {
    const unsigned char *p = (const unsigned char *)*s;
    uint32_t c = *p++;
    if (c >= 0xc0 && (*p & 0xc0) == 0x80) {
        if (c < 0xe0) c = (c & 0x1f) << 6 | (*p++ & 0x3f);
        else if (c < 0xf0 && (p[1] & 0xc0) == 0x80) c = (c & 0x0f) << 12 | (p[0] & 0x3fu) << 6 | (p[1] & 0x3f), p += 2;
        else c = '?';
    }
    *s = (const char *)p;
    return c;
}

enum { TX_TABULAR = 1 };   // digits at the widest digit's advance (a counter that does not jitter)

typedef struct {
    int face;
    float px;            // pixels per em
    uint32_t color;
    float track;         // extra advance per glyph, pixels
    float glow;          // a soft glow of this radius under the text (0: none)
    uint32_t glow_color;
    float weight;        // extra weight, pixels
    int flags;
} Font;

static float digit_adv(int face) {
    float m = 0;
    for (int d = '0'; d <= '9'; d++) {
        float a = overlay_font_glyph[face][d - 32].adv64 / 64.f;
        m = a > m ? a : m;
    }
    return m;
}

static float text_w(const Font *f, const char *s) {
    float k = f->px / FONT_EM, w = 0, best = 0, dig = f->flags & TX_TABULAR ? digit_adv(f->face) : 0;
    while (*s) {
        uint32_t c = utf8_next(&s);
        if (c == '\n') {
            best = w > best ? w : best, w = 0;
            continue;
        }
        float a = c >= '0' && c <= '9' && dig > 0 ? dig : overlay_font_glyph[f->face][glyph_index(c)].adv64 / 64.f;
        w += a * k + f->track;
    }
    if (w > best) best = w;
    return best > 0 ? best - f->track : 0;
}

static void glyphs(const Font *f, float x, float base, const char *s, uint32_t color, float soft, float weight) {
    float k = f->px / FONT_EM, dig = f->flags & TX_TABULAR ? digit_adv(f->face) : 0, x0 = x;
    base = floorf(base + 0.5f);
    while (*s) {
        uint32_t c = utf8_next(&s);
        if (c == '\n') {
            x = x0, base += floorf(f->px * 1.25f + 0.5f);
            continue;
        }
        const FontGlyph *g = &overlay_font_glyph[f->face][glyph_index(c)];
        float adv = g->adv64 / 64.f, off = 0;
        if (c >= '0' && c <= '9' && dig > 0) off = (dig - adv) / 2, adv = dig;
        if (g->w) {
            OvInst *i = push();
            if (!i) return;
            *i = (OvInst){{x + (off + g->ox) * k, base + g->oy * k, g->w * k, g->h * k},
                        {(float)g->x / FONT_ATLAS_W, (float)g->y / FONT_ATLAS_H, (float)(g->x + g->w) / FONT_ATLAS_W,
                         (float)(g->y + g->h) / FONT_ATLAS_H},
                        color, color, (float)M_GLYPH, k, weight, 0, soft, 0};
        }
        x += adv * k + f->track;
    }
}

// The text with its left end at x and its baseline at `base`; returns its width
static float text(const Font *f, float x, float base, const char *s) {
    if (f->glow > 0.f && (f->glow_color >> 24)) {
        float most = FONT_SPREAD * f->px / FONT_EM * 0.9f;   // the field ends there
        glyphs(f, x, base, s, f->glow_color, f->glow < most ? f->glow : most, f->weight);
    }
    glyphs(f, x, base, s, f->color, 0, f->weight);
    return text_w(f, s);
}

static float text_right(const Font *f, float right, float base, const char *s) {
    float w = text_w(f, s);
    text(f, right - w, base, s);
    return w;
}

// s cut to max_w with an ellipsis, into out
static const char *fit(const Font *f, const char *s, float max_w, char *out, size_t n) {
    if (text_w(f, s) <= max_w) return s;
    snprintf(out, n, "%s", s);
    size_t len = strlen(out);
    while (len > 0) {
        do len--;
        while (len > 0 && (out[len] & 0xc0) == 0x80);
        snprintf(out + len, n - len, "\xe2\x80\xa6");
        if (text_w(f, out) <= max_w) break;
    }
    return out;
}

// Wrapped at width w, at most max_lines; returns the lines drawn
static int text_wrap(const Font *f, float x, float base, float w, float line_h, int max_lines, const char *s) {
    int lines = 0;
    char line[256];
    while (*s && lines < max_lines) {
        size_t n = 0, cut = 0;
        while (s[n] && s[n] != '\n') {
            size_t m = n + 1;
            while ((s[m] & 0xc0) == 0x80) m++;
            snprintf(line, sizeof line, "%.*s", (int)m, s);
            if (text_w(f, line) > w && cut) break;
            if (s[n] == ' ') cut = n;
            n = m;
        }
        size_t take = s[n] && s[n] != '\n' && cut ? cut : n;
        snprintf(line, sizeof line, "%.*s", (int)take, s);
        text(f, x, base + lines * line_h, line);
        lines++;
        s += take;
        while (*s == ' ' || *s == '\n') s++;
    }
    return lines;
}

// ---- the theme
#define C_TEXT rgba(242, 246, 250, 255)
#define C_SOFT rgba(196, 212, 224, 255)        // body text
#define C_DIM rgba(128, 156, 176, 255)
#define C_FAINT rgba(78, 104, 124, 255)
#define C_CYAN rgba(150, 214, 238, 255)        // borders, ornaments
#define C_BLUE rgba(104, 186, 228, 255)        // the highlight's colour
#define C_GOLD rgba(232, 204, 140, 255)
#define C_GOLD_HI rgba(255, 228, 160, 255)
#define C_AMBER rgba(236, 170, 64, 255)
#define C_GOOD rgba(112, 226, 150, 255)
#define C_FAIR rgba(240, 206, 90, 255)
#define C_BAD rgba(240, 104, 96, 255)

static Font font(int face, float px, uint32_t color) { return (Font){face, px, color, 0, 0, 0, 0, 0}; }

static uint32_t fps_color(float fps) { return fps >= 55 ? C_GOOD : fps >= 28 ? C_FAIR : C_BAD; }

// The crystal of the title, centred at (cx, cy), h tall: drawn facets, a glow behind
static void crystal(float cx, float cy, float h, float a) {
    float w = h * 0.56f;
    rhombus(cx, cy, w * 1.9f, h * 1.5f, fade(rgba(110, 200, 255, 90), a), fade(rgba(110, 200, 255, 0), a), G_RADIAL, 0, 0);
    rhombus(cx, cy, w, h, fade(rgba(226, 246, 255, 255), a), fade(rgba(76, 120, 214, 255), a), G_DOWN, 0, 0);
    // the left facet lighter, the right darker, the girdle
    rhombus(cx - w * 0.18f, cy, w * 0.42f, h * 0.96f, fade(rgba(255, 255, 255, 120), a), fade(rgba(190, 230, 255, 30), a),
            G_DOWN, 0, 0);
    rhombus(cx + w * 0.2f, cy + h * 0.05f, w * 0.36f, h * 0.8f, fade(rgba(30, 60, 140, 70), a), fade(rgba(30, 60, 140, 0), a),
            G_DOWN, 0, 0);
    box(cx - w * 0.5f, cy - h * 0.06f, w, h * 0.012f + 0.6f, 0, fade(rgba(255, 255, 255, 110), a));
    rhombus(cx, cy, w, h, fade(rgba(255, 255, 255, 200), a), fade(rgba(255, 255, 255, 200), a), G_NONE, h * 0.025f + 0.5f, 0);
}

// The DualShock 4's buttons for the hints, drawn (no glyphs needed): returns the width
enum { BTN_CONFIRM, BTN_BACK, BTN_DPAD_V, BTN_DPAD_H };
static float button(int which, int circle, float cx, float cy, float r, float a) {
    outline(cx - r, cy - r, 2 * r, 2 * r, r, r * 0.16f, fade(C_DIM, a));
    if (which == BTN_DPAD_V || which == BTN_DPAD_H) {
        float t = r * 0.5f, o = r * 0.45f;
        float ang = which == BTN_DPAD_V ? 0.f : 1.5707963f;
        float dx = which == BTN_DPAD_V ? 0 : o, dy = which == BTN_DPAD_V ? o : 0;
        triangle(cx - dx, cy - dy, t, t * 0.7f, ang == 0.f ? 0.f : -ang, fade(C_TEXT, a));
        triangle(cx + dx, cy + dy, t, t * 0.7f, ang == 0.f ? 3.1415926f : ang, fade(C_TEXT, a));
        return 2 * r;
    }
    int cross = (which == BTN_CONFIRM) == !circle;   // the confirm button: Cross unless the pad layout is Japanese
    if (circle < 0) {                                // no DS4: the Switch's A and B
        Font f = font(FONT_BLACK, r * 1.15f, fade(C_TEXT, a));
        const char *l = which == BTN_CONFIRM ? "A" : "B";
        text(&f, cx - text_w(&f, l) / 2, cy + r * 0.42f, l);
    } else if (cross) {
        float l = r * 1.05f, t = r * 0.2f;
        uint32_t c = fade(rgba(124, 170, 236, 255), a);
        shape(M_BOX, cx - l / 2, cy - t / 2, l, t, t / 2, c, c, G_NONE, 0, 0, 0.7853982f);
        shape(M_BOX, cx - l / 2, cy - t / 2, l, t, t / 2, c, c, G_NONE, 0, 0, -0.7853982f);
    } else {
        float rr = r * 0.48f;
        outline(cx - rr, cy - rr, 2 * rr, 2 * rr, rr, r * 0.2f, fade(rgba(236, 108, 108, 255), a));
    }
    return 2 * r;
}

// A shoulder button's name in a rounded box ("L1"); returns its width
static float keycap(const char *label, float x, float y, float h, float a) {
    Font f = font(FONT_BLACK, h * 0.58f, fade(C_TEXT, a));
    float w = text_w(&f, label) + h * 0.8f;
    w = w < h * 1.5f ? h * 1.5f : w;
    outline(x, y, w, h, h * 0.3f, h * 0.07f, fade(C_DIM, a));
    text(&f, x + (w - text_w(&f, label)) / 2, y + h * 0.71f, label);
    return w;
}

// ---- the menu
static struct {
    float hl_y;          // the highlight's y (follows the selection; < 0: jumps to it)
    int hl_tab, hl_row;
    float hl_h;          // the screen's height it was placed for
    float nudge;         // the value's nudge after a change
    int first;           // the first row shown (the list scrolls)
    char last_value[72];
} U = {.hl_y = -1};

static void draw_menu(const QmView *v, float W, float H, float dt) {
    const float u = H / 720.f, t = v->slide;
    const float PW = fminf(W * 0.47f, 600 * u), x0 = -PW * (1 - t), pad = 40 * u, right = x0 + PW - pad;
    const float a = 0.6f + 0.4f * t;   // the panel's opacity while it slides

    // the game behind: dimmed, darker towards the panel
    box(0, 0, W, H, 0, rgba(0, 0, 0, (int)(92 * t)));
    box_grad(x0 + PW, 0, 420 * u, H, 0, rgba(2, 8, 14, (int)(150 * t)), rgba(2, 8, 14, 0), G_RIGHT);
    // the panel: deep navy to teal, a crystal's outline in its corner, the edge's double line and diamonds
    box_grad(x0, 0, PW, H, 0, fade(rgba(20, 44, 60, 236), a), fade(rgba(7, 16, 26, 244), a), G_DOWN);
    box_grad(x0, 0, PW, 200 * u, 0, fade(rgba(90, 170, 210, 34), a), fade(rgba(90, 170, 210, 0), a), G_DOWN);
    rhombus(x0 + PW * 0.82f, 150 * u, 250 * u, 400 * u, fade(rgba(150, 214, 238, 18), a), 0, G_NONE, 1.2f * u, 0);
    rhombus(x0 + PW * 0.82f, 150 * u, 200 * u, 320 * u, fade(rgba(150, 214, 238, 12), a), 0, G_NONE, 1.f * u, 0);
    box(x0 + PW - 2 * u, 0, 1.6f * u, H, 0, fade(rgba(150, 214, 238, 170), a));
    box(x0 + PW - 7 * u, 0, 1.f * u, H, 0, fade(rgba(150, 214, 238, 56), a));
    shape(M_BOX, x0 + PW - 2 * u, 0, 2 * u, H, 0, fade(rgba(120, 200, 240, 60), a), 0, G_NONE, 0, 10 * u, 0);
    for (int e = 0; e < 2; e++) {
        float ey = e ? H - 30 * u : 30 * u;
        rhombus(x0 + PW - 1.2f * u, ey, 10 * u, 14 * u, fade(C_CYAN, a), fade(C_CYAN, a), G_NONE, 0, 0);
        rhombus(x0 + PW - 1.2f * u, ey, 18 * u, 24 * u, fade(rgba(150, 214, 238, 120), a), 0, G_NONE, 1.f * u, 0);
    }

    // the title: the crystal, FINAL FANTASY over RESONANCE, the version
    float y = 40 * u;
    crystal(x0 + pad + 13 * u, y + 24 * u, 50 * u, a);
    float tx = x0 + pad + 40 * u;
    Font small_caps = font(FONT_REGULAR, 12.5f * u, fade(C_CYAN, a));
    small_caps.track = 3.2f * u;
    text(&small_caps, tx + 2 * u, y + 13 * u, "FINAL FANTASY");
    Font title = font(FONT_BLACK, 33 * u, fade(C_TEXT, a));
    title.track = 2.4f * u;
    title.glow = 5 * u;
    title.glow_color = fade(rgba(120, 200, 255, 150), a);
    float tw = text(&title, tx, y + 46 * u, "RESONANCE");
    Font sub = font(FONT_REGULAR, 12 * u, fade(C_DIM, a));
    sub.track = 1.2f * u;
    char st[64];
    snprintf(st, sizeof st, "QUICK MENU  \xc2\xb7  PS4  \xc2\xb7  %s%s", v->version[0] >= '0' && v->version[0] <= '9' ? "v" : "",
             v->version);
    text(&sub, tx + 2 * u, y + 66 * u, st);
    (void)tw;
    y += 92 * u;
    rule(x0 + pad, y, PW - 2 * pad, 1.f * u, fade(rgba(150, 214, 238, 110), a), 0);
    y += 16 * u;

    // the tabs between L1 and R1: as large as fits
    const float cap_h = 21 * u;
    float avail = PW - 2 * pad - 2 * (cap_h * 1.5f + 12 * u);
    Font tf = font(FONT_BLACK, 13 * u, 0);
    tf.track = 1.1f * u;
    float gap = 16 * u, names = 0;
    for (int i = 0; i < QM_TABS; i++) names += text_w(&tf, v->tab_name[i]);
    while (names + gap * (QM_TABS - 1) > avail && tf.px > 9 * u) {
        float s = (tf.px - 0.5f * u) / tf.px;
        tf.px -= 0.5f * u, tf.track *= s, names *= s, gap = gap > 10 * u ? gap - 1 * u : gap;
    }
    float spare = avail - names - gap * (QM_TABS - 1);
    gap += spare > 0 ? spare / (QM_TABS - 1) : 0;
    float cx = x0 + pad;
    cx += keycap("L1", cx, y, cap_h, a) + 12 * u;
    for (int i = 0; i < QM_TABS; i++) {
        int on = i == v->tab;
        tf.color = fade(on ? C_TEXT : rgba(122, 150, 170, 255), a);
        tf.glow = on ? 4 * u : 0;
        tf.glow_color = fade(rgba(120, 200, 255, 140), a);
        float w = text(&tf, cx, y + cap_h * 0.5f + tf.px * 0.36f, v->tab_name[i]);
        if (on) {
            float ly = y + cap_h + 6 * u;
            box_grad(cx - 4 * u, ly, w / 2 + 4 * u, 1.6f * u, 0, fade(C_CYAN, 0), fade(C_CYAN, a), G_RIGHT);
            box_grad(cx + w / 2, ly, w / 2 + 4 * u, 1.6f * u, 0, fade(C_CYAN, a), fade(C_CYAN, 0), G_RIGHT);
            rhombus(cx + w / 2, ly + 0.8f * u, 7 * u, 9 * u, fade(C_TEXT, a), fade(C_CYAN, a), G_DOWN, 0, 0);
        }
        cx += w + gap;
    }
    keycap("R1", x0 + PW - pad - cap_h * 1.5f, y, cap_h, a);
    y += cap_h + 22 * u;

    // the rows: as many as fit above the description and the hints; the list scrolls with the selection
    const float row_h = 38 * u, rows_top = y, bottom = H - 62 * u, desc_h = 116 * u;
    int visible = (int)((bottom - desc_h - rows_top) / row_h);
    if (visible < 3) visible = 3;
    if (v->tab != U.hl_tab) U.first = 0;
    if (v->sel >= 0) {
        if (v->sel < U.first) U.first = v->sel;
        if (v->sel >= U.first + visible) U.first = v->sel - visible + 1;
    }
    if (U.first > v->nrows - visible) U.first = v->nrows - visible;
    if (U.first < 0) U.first = 0;
    if (v->sel >= 0) {
        float target = rows_top + (v->sel - U.first) * row_h;
        int jump = U.hl_y < 0 || v->tab != U.hl_tab || dt <= 0 || t < 1.f || H != U.hl_h;
        U.hl_y = jump ? target : U.hl_y + (target - U.hl_y) * fminf(1.f, dt * 18.f);
        if (v->sel == U.hl_row && v->tab == U.hl_tab && strcmp(U.last_value, v->row[v->sel].value)) U.nudge = 1.f;
        snprintf(U.last_value, sizeof U.last_value, "%s", v->row[v->sel].value);
    }
    U.hl_tab = v->tab, U.hl_row = v->sel, U.hl_h = H;
    U.nudge *= fmaxf(0.f, 1.f - dt * 10.f);
    if (v->sel >= 0) {   // the light-blue bar, its edges, the double diamond cursor
        float hy = U.hl_y, bx = x0 + pad - 16 * u, bw = PW - pad + 16 * u - 9 * u;
        box_grad(bx, hy + 2 * u, bw, row_h - 4 * u, 0, fade(rgba(110, 196, 236, 150), a), fade(rgba(60, 130, 180, 0), a), G_RIGHT);
        box_grad(bx, hy + 2 * u, bw * 0.8f, 1.2f * u, 0, fade(rgba(200, 240, 255, 190), a), fade(rgba(200, 240, 255, 0), a), G_RIGHT);
        box_grad(bx, hy + row_h - 3.2f * u, bw * 0.8f, 1.2f * u, 0, fade(rgba(200, 240, 255, 150), a),
                 fade(rgba(200, 240, 255, 0), a), G_RIGHT);
        box(bx, hy + 2 * u, 2.4f * u, row_h - 4 * u, 0, fade(rgba(220, 246, 255, 230), a));
        float dy = hy + row_h / 2, dx = x0 + pad - 30 * u;
        if (dx > x0 + 4 * u) {
            rhombus(dx, dy, 11 * u, 15 * u, fade(rgba(200, 240, 255, 220), a), 0, G_NONE, 1.3f * u, 0);
            rhombus(dx + 7 * u, dy, 11 * u, 15 * u, fade(rgba(255, 255, 255, 255), a), fade(rgba(130, 200, 240, 255), a),
                    G_DOWN, 0, 0);
        }
    }
    Font lf = font(FONT_REGULAR, 17.5f * u, 0), vf = font(FONT_BLACK, 14.5f * u, 0), inf = font(FONT_REGULAR, 14 * u, 0);
    for (int i = U.first; i < v->nrows && i < U.first + visible; i++) {
        const float ry = rows_top + (i - U.first) * row_h, mid = ry + row_h / 2, base = mid + 6 * u;
        const int sel = i == v->sel, kind = v->row[i].kind;
        // a plate as the game's command rows have, with its thin left bar
        if (!sel) {
            box(x0 + pad - 16 * u, ry + 3 * u, PW - pad + 7 * u, row_h - 6 * u, 0, fade(rgba(160, 210, 240, 9), a));
            box(x0 + pad - 16 * u, ry + 3 * u, 1.4f * u, row_h - 6 * u, 0, fade(rgba(150, 214, 238, kind == QM_INFO ? 40 : 90), a));
        }
        lf.color = fade(sel ? C_TEXT : kind == QM_INFO ? C_DIM : rgba(214, 226, 236, 255), a);
        lf.glow = sel ? 3.5f * u : 0;
        lf.glow_color = fade(rgba(170, 225, 255, 120), a);
        float lw = text(&lf, x0 + pad, base, v->row[i].label);
        float vx = right;   // values right-aligned there
        char buf[96];
        switch (kind) {
        case QM_CHOICE: {
            float aw = 6 * u, shift = sel ? U.nudge * 4 * u : 0;
            vf.color = fade(sel ? C_GOLD_HI : C_GOLD, a);
            vf.glow = sel ? 3 * u : 0;
            vf.glow_color = fade(rgba(255, 200, 120, 90), a);
            const char *val = fit(&vf, v->row[i].value, vx - aw * 2 - 10 * u - (x0 + pad + lw + 40 * u), buf, sizeof buf);
            float w = text_w(&vf, val);
            float vl = vx - aw * 2 - 10 * u - w;
            text(&vf, vl + shift, v->row[i].nopt ? base - 3 * u : base, val);   // (raised over its position marks)
            if (sel) {
                float ay = v->row[i].nopt ? mid - 3 * u : mid;
                triangle(vl - 12 * u, ay, aw * 1.5f, aw * 1.1f, -1.5707963f, fade(C_CYAN, a));
                triangle(vx - aw, ay, aw * 1.5f, aw * 1.1f, 1.5707963f, fade(C_CYAN, a));
            }
            // the position among the options: small diamonds under the value
            int n = v->row[i].nopt;
            float step = 9 * u, mx = vx - aw * 2 - 10 * u - (n - 1) * step - 2.5f * u;
            for (int k = 0; k < n; k++)
                if (k == v->row[i].opt) rhombus(mx + k * step, mid + 10.5f * u, 5.5f * u, 7 * u, fade(sel ? C_GOLD_HI : C_GOLD, a), 0, G_NONE, 0, 0);
                else rhombus(mx + k * step, mid + 10.5f * u, 4.5f * u, 6 * u, fade(C_FAINT, a), 0, G_NONE, 0.9f * u, 0);
            vx = vl - 18 * u;
            break;
        }
        case QM_SWITCH: {
            int on = v->row[i].on;
            float sw = 40 * u, sh = 20 * u, sx = vx - sw, sy = mid - sh / 2;
            if (on) box_grad(sx, sy, sw, sh, sh / 2, fade(rgba(120, 210, 240, 255), a), fade(rgba(60, 140, 200, 255), a), G_RIGHT);
            else box(sx, sy, sw, sh, sh / 2, fade(rgba(40, 56, 70, 255), a));
            outline(sx, sy, sw, sh, sh / 2, 1.f * u, fade(on ? rgba(210, 245, 255, 200) : rgba(110, 136, 156, 160), a));
            float kx = on ? sx + sw - sh / 2 : sx + sh / 2, kr = sh / 2 - 3.5f * u;
            box(kx - kr, mid - kr, 2 * kr, 2 * kr, kr, fade(on ? rgba(255, 255, 255, 255) : rgba(160, 176, 188, 255), a));
            Font sf = font(FONT_BLACK, 11.5f * u, fade(on ? (sel ? C_GOLD_HI : C_GOLD) : C_DIM, a));
            sf.track = 1 * u;
            vx = sx - 10 * u - text_right(&sf, sx - 10 * u, mid + 4 * u, on ? "ON" : "OFF") - 14 * u;
            break;
        }
        case QM_ACTION: {
            Font bf = font(FONT_BLACK, 12 * u, fade(C_TEXT, a));
            bf.track = 0.8f * u;
            float r = 7 * u, bw = text_w(&bf, v->row[i].value) + 2 * r + 24 * u, bh = 24 * u, bx = vx - bw, by = mid - bh / 2;
            if (sel) box_grad(bx, by, bw, bh, 4 * u, fade(rgba(110, 196, 236, 230), a), fade(rgba(50, 110, 170, 230), a), G_DOWN);
            outline(bx, by, bw, bh, 4 * u, 1.1f * u, fade(sel ? rgba(220, 246, 255, 230) : rgba(110, 150, 176, 200), a));
            if (sel) box(bx + 9 * u, mid - r, 2 * r, 2 * r, r, fade(rgba(10, 28, 42, 220), a));
            button(BTN_CONFIRM, v->confirm_circle, bx + 9 * u + r, mid, r, a);
            text(&bf, bx + 16 * u + 2 * r, mid + 4.5f * u, v->row[i].value);
            vx = bx - 14 * u;
            break;
        }
        default: {
            inf.color = fade(C_SOFT, a);
            const char *s = fit(&inf, v->row[i].value, right - (x0 + pad + lw + 24 * u), buf, sizeof buf);
            text_right(&inf, right, base - 1 * u, s);
            vx = right - text_w(&inf, s) - 14 * u;
            break;
        }
        }
        if (v->row[i].pending)   // changed: the game gets it at the next start
            rhombus(vx, mid - 3 * u, 7 * u, 9 * u, fade(C_AMBER, a), 0, G_NONE, 0, 0);
    }
    if (v->nrows > visible) {   // where the list is
        char where[32];
        snprintf(where, sizeof where, "%d\xe2\x80\x93%d of %d", U.first + 1, U.first + visible < v->nrows ? U.first + visible : v->nrows,
                 v->nrows);
        Font wf = font(FONT_REGULAR, 11 * u, fade(C_FAINT, a));
        text_right(&wf, right, rows_top - 4 * u, where);
    }
    y = rows_top + (v->nrows < visible ? v->nrows : visible) * row_h + 14 * u;

    // the selected row's description, a NEXT START tag for the settings read at start
    rule(x0 + pad, y, PW - 2 * pad, 1.f * u, fade(rgba(150, 214, 238, 100), a), 1);
    y += 20 * u;
    if (v->sel >= 0 && v->row[v->sel].restart) {
        Font tg = font(FONT_BLACK, 10.5f * u, fade(rgba(30, 20, 6, 255), a));
        tg.track = 1 * u;
        float w = text_w(&tg, "NEXT START") + 14 * u, h = 17 * u;
        box(x0 + pad, y, w, h, 3 * u, fade(C_AMBER, a));
        text(&tg, x0 + pad + 7 * u, y + 12.3f * u, "NEXT START");
        Font nf = font(FONT_REGULAR, 12.5f * u, fade(C_AMBER, a));
        text(&nf, x0 + pad + w + 10 * u, y + 12.5f * u,
             v->row[v->sel].pending ? "changed: applies when the game is started again" : "applies when the game is started again");
        y += h + 10 * u;
    }
    Font hf = font(FONT_REGULAR, 14 * u, fade(C_SOFT, a));
    if (v->help[0]) y += text_wrap(&hf, x0 + pad, y + 13 * u, PW - 2 * pad, 19 * u, 4, v->help) * 19 * u;
    if (v->status[0]) {
        Font sf = font(FONT_REGULAR, 13.5f * u, fade(rgba(130, 232, 200, 255), a));
        text(&sf, x0 + pad, y + 18 * u, v->status);
    }

    // the buttons' hints
    const float fy = H - 34 * u, r = 8 * u;
    rule(x0 + pad, fy - 22 * u, PW - 2 * pad, 1.f * u, fade(rgba(150, 214, 238, 80), a), 0);
    float hx = x0 + pad;
    Font hint_f = font(FONT_REGULAR, 13 * u, fade(C_DIM, a));
    const int kind = v->sel >= 0 ? v->row[v->sel].kind : -1;
#define HINT(btn, label) (hx += button(btn, v->confirm_circle, hx + r, fy, r, a) + 6 * u, hx += text(&hint_f, hx, fy + 4.5f * u, label) + 18 * u)
    if (v->sel >= 0) HINT(BTN_DPAD_V, "Move");
    if (kind == QM_CHOICE) HINT(BTN_DPAD_H, "Change");
    if (kind == QM_SWITCH) HINT(BTN_CONFIRM, "Switch");
    if (kind == QM_ACTION) HINT(BTN_CONFIRM, "Select");
    HINT(BTN_BACK, "Close");
#undef HINT
    hx += keycap("L1", hx, fy - 9 * u, 18 * u, a) + 4 * u;
    hx += keycap("R1", hx, fy - 9 * u, 18 * u, a) + 6 * u;
    text(&hint_f, hx, fy + 4.5f * u, "Tab");
    Font cf = font(FONT_REGULAR, 11.5f * u, fade(C_FAINT, a));
    text_right(&cf, right, fy + 4 * u, v->combo);
}

// ---- the frame counter
static void draw_counter(const OvCounter *T, float W, float H, float menu_slide) {
    const float u = H / 720.f, margin = 16 * u, px = 11 * u, py = 8 * u;
    int pos = T->corner;
    if (menu_slide > 0.f && (pos == POS_TL || pos == POS_BL)) pos = pos == POS_TL ? POS_TR : POS_BR;   // not under the panel
    char num[16], ms[24];
    snprintf(num, sizeof num, "%.0f", T->fps);
    snprintf(ms, sizeof ms, "%.1f ms", T->ms);
    Font nf = font(FONT_BLACK, 24 * u, C_TEXT);
    nf.flags = TX_TABULAR;
    Font lf = font(FONT_BLACK, 10.5f * u, C_DIM), mf = font(FONT_REGULAR, 12 * u, C_SOFT), sf = font(FONT_REGULAR, 11.5f * u, C_SOFT);
    mf.flags = sf.flags = TX_TABULAR;
    lf.track = 1 * u;
    float head_w = 14 * u + text_w(&nf, "000") + 6 * u + text_w(&lf, "FPS") + 14 * u + text_w(&mf, "00.0 ms");
    float w = head_w + 2 * px, h = 30 * u + 2 * py;
    char detail[64], perf[1024] = "";
    const char *perf_lines = perf;
    int nperf = 0;
    const float graph_h = 42 * u;
    if (T->mode == 2) {
        snprintf(detail, sizeof detail, "%.1f\xe2\x80\x93%.1f ms over the last second", T->ms_min, T->ms_max);
        snprintf(perf, sizeof perf, "%s", T->perf ? T->perf : "");
        if (!strncmp(perf, "FPS", 3)) {   // its own FPS line: shown above already
            const char *nl = strchr(perf, '\n');
            perf_lines = nl ? nl + 1 : "";
        }
        for (const char *p = perf_lines; *p; p++) nperf += *p == '\n';
        nperf += *perf_lines != 0;
        float dw = text_w(&sf, detail), pw = text_w(&sf, perf_lines);
        w = fmaxf(w, fminf(fmaxf(dw, pw), 360 * u) + 2 * px);   // (longer lines are cut with an ellipsis)
        w = fmaxf(w, 230 * u);
        h += 17 * u + graph_h + 10 * u + nperf * 16 * u;
    }
    float x = pos == POS_TR || pos == POS_BR ? W - margin - w : margin;
    float y = pos == POS_BL || pos == POS_BR ? H - margin - h : margin;
    box_grad(x, y, w, h, 5 * u, rgba(18, 38, 52, 210), rgba(8, 18, 28, 222), G_DOWN);
    outline(x, y, w, h, 5 * u, 1.f * u, rgba(150, 214, 238, 90));
    uint32_t fc = fps_color(T->fps);
    float cy = y + py + 15 * u;
    rhombus(x + px + 5 * u, cy, 9 * u, 12 * u, fc, fade(fc, 0.6f), G_DOWN, 0, 0);
    float cx = x + px + 14 * u;
    nf.glow = 3 * u, nf.glow_color = fade(fc, 0.45f);
    cx += text(&nf, cx, cy + 9 * u, num) + 6 * u;
    cx += text(&lf, cx, cy + 9 * u, "FPS") + 14 * u;
    text(&mf, cx, cy + 9 * u, ms);
    if (T->mode == 2) {
        float yy = y + py + 30 * u;
        text(&sf, x + px, yy + 12 * u, detail);
        yy += 17 * u;
        // the last 120 frame times, 0..50 ms, with the 60 and 30 fps lines
        float gx = x + px, gw = w - 2 * px;
        box(gx, yy, gw, graph_h, 2 * u, rgba(255, 255, 255, 12));
        float l60 = yy + graph_h - graph_h * 16.7f / 50.f, l30 = yy + graph_h - graph_h * 33.3f / 50.f;
        box(gx, l60, gw, 1.f * u, 0, fade(C_GOOD, 0.4f));
        box(gx, l30, gw, 1.f * u, 0, fade(C_FAIR, 0.4f));
        Font gl = font(FONT_REGULAR, 9 * u, rgba(200, 214, 224, 140));
        text_right(&gl, gx + gw - 2 * u, l60 - 2 * u, "16.7");
        text_right(&gl, gx + gw - 2 * u, l30 - 2 * u, "33.3");
        uint64_t have = T->n < T->ring ? T->n : T->ring;
        int n = have > 1 ? (int)(have - 1 < 120 ? have - 1 : 120) : 0;
        float step = gw / 119.f, prev_x = 0, prev_y = 0;
        for (int i = 0; i < n; i++) {   // oldest first
            uint64_t k = T->n - (uint64_t)n + (uint64_t)i;
            uint64_t a = T->times[(k - 1) % T->ring], b = T->times[k % T->ring];
            float msv = b > a ? (float)((double)(b - a) / 1e6) : 0.f;
            float px_ = gx + gw - (n - 1 - i) * step, py_ = yy + graph_h - graph_h * fminf(msv, 50.f) / 50.f;
            if (i) segment(prev_x, prev_y, px_, py_, 1.5f * u, msv > 34.f ? C_BAD : msv > 17.5f ? C_FAIR : C_TEXT);
            prev_x = px_, prev_y = py_;
        }
        yy += graph_h + 10 * u;
        if (*perf_lines) {
            sf.color = rgba(220, 230, 238, 255);
            char line[200], cut[200];
            const char *p = perf_lines;
            for (int i = 0; i < nperf && *p; i++) {
                const char *nl = strchr(p, '\n');
                int len = nl ? (int)(nl - p) : (int)strlen(p);
                snprintf(line, sizeof line, "%.*s", len, p);
                text(&sf, x + px, yy + 11 * u + i * 16 * u, fit(&sf, line, w - 2 * px, cut, sizeof cut));
                p += len + (nl ? 1 : 0);
            }
        }
    }
}

// ---- the note after the menu closed
static void draw_toast(const QmView *v, float W, float H) {
    const float u = H / 720.f, a = v->toast;
    Font f = font(FONT_REGULAR, 15 * u, fade(C_TEXT, a));
    float w = text_w(&f, v->toast_text) + 54 * u, h = 36 * u;
    float x = W - 30 * u - w, y = H - 34 * u - h + (1 - a) * 10 * u;
    box_grad(x, y, w, h, 5 * u, fade(rgba(20, 44, 60, 238), a), fade(rgba(8, 18, 28, 244), a), G_DOWN);
    outline(x, y, w, h, 5 * u, 1.f * u, fade(rgba(150, 214, 238, 140), a));
    box(x + 1 * u, y + 7 * u, 2.4f * u, h - 14 * u, 0, fade(v->toast_ok ? C_CYAN : C_BAD, a));
    uint32_t ic = v->toast_ok ? C_GOOD : C_BAD;
    rhombus(x + 20 * u, y + h / 2, 10 * u, 13 * u, fade(ic, a), fade(ic, a * 0.6f), G_DOWN, 0, 0);
    text(&f, x + 34 * u, y + h / 2 + 5.5f * u, v->toast_text);
}

static int hexval(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : 0; }

void ovui_font(uint32_t *w, uint32_t *h) { *w = FONT_ATLAS_W, *h = FONT_ATLAS_H; }

void ovui_font_texels(uint8_t *dst) {
    for (size_t i = 0; i < (size_t)FONT_ATLAS_W * FONT_ATLAS_H; i++)
        dst[i] = (uint8_t)(hexval(overlay_font_sdf_hex[2 * i]) << 4 | hexval(overlay_font_sdf_hex[2 * i + 1]));
}

uint32_t ovui_build(OvInst *out, uint32_t max, const QmView *v, const OvCounter *c, float W, float H, float dt,
                    int *overflow) {
    B.q = out, B.n = 0, B.max = max, B.overflow = 0;
    if (v->slide > 0.f) draw_menu(v, W, H, dt);
    else U.hl_y = -1;
    if (c && c->mode) draw_counter(c, W, H, v->slide);
    if (v->toast > 0.f) draw_toast(v, W, H);
    if (overflow) *overflow = B.overflow;
    return B.n;
}
