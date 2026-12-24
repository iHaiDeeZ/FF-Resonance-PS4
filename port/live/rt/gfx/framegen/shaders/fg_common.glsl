// fg_common.glsl - what every frame generation pass shares (framegen.c FgPc and the one descriptor set layout).
// FF Resonance's own code. The set (framegen.c fg_dsl): bindings 0..5 combined image samplers (linear, clamp),
// 6..8 storage images (write-only, declared without a format: storageImageWriteWithoutFormat, which RADV GFX7 and
// lavapipe have), 9..13 storage buffers. Push constants: 64 bytes, a/b integers, f/g floats; each pass says what they
// hold. FP32 only (no float16 on GFX7); RG16F / RGBA16F / R8 storage images are format conversions, not FP16 math.
#ifndef FG_COMMON_GLSL
#define FG_COMMON_GLSL

layout(push_constant) uniform FgPc
{
    ivec4 a;
    ivec4 b;
    vec4 f;
    vec4 g;
} pc;

// The optical flow's luma pyramid is R8 UNORM: a value k of 0..255 is stored as k / 255 and read back exactly.
// luma_at and luma_px are from github.com/Swordpdf/ps5-fgng shaders/fsr3/fsr3_block.glsl (SPDX-License-Identifier: MIT).
uint luma_at(sampler2D s, ivec2 q) { return uint(texelFetch(s, q, 0).x * 255.0 + 0.5); }
vec4 luma_px(uint l) { return vec4(float(l) / 255.0, 0.0, 0.0, 0.0); }

// Scene change state (of_scd.comp, of_scd_fin.comp; read by of_search, of_scale and fg_resolve)
#define FG_SCD_BLOCK                                                                                                   \
    {                                                                                                                  \
        uint flags; /* bit 0: the scene changed between the two frames */                                              \
        uint history;                                                                                                  \
        float last_val;                                                                                                \
        uint cuts;                                                                                                     \
        float div[9];                                                                                                  \
    }

#endif
