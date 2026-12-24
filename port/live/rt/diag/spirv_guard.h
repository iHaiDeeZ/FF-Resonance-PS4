// NaN / Inf guard for what shaders write to images (diag_nan_guard; diag/vk_diag.inc, gfx/vk_backend.c module_for).
//
// Why: Maxwell's float multiplies run in "FMZ" mode in much of the game's code (0 x anything = 0, as Direct3D 9 did),
// and its saturate turns NaN into 0. The translated SPIR-V on another GPU keeps IEEE rules: 0 x Inf = NaN, and a clamp
// of NaN is undefined (AMD can keep the NaN). A NaN written to a float render target or storage image never leaves it
// again where a temporal pass (TAA, TSR, motion blur, auto exposure) blends it into its history: a black block that
// stays on the screen until the camera cuts. The guard stores 0 wherever a shader would write NaN to a float image,
// which is what the Switch's arithmetic would have produced in those cases; it costs two ALU instructions per value
// written. (Inf is left alone: an HDR value above the half-float range is Inf on the Switch as well, and making it 0
// would blacken the brightest pixels; where an Inf turns into NaN later, that write is guarded.)
//
// The module is rewritten:
//   fragment shaders: every OpStore to an Output variable (or an access chain into one) whose value is a 32-bit float
//                     scalar or vector (colour targets, the depth output);
//   fragment and compute shaders: every OpImageWrite of a float image whose texel is a 32-bit float scalar or vector
//                     (UE's compute passes write their targets so: TAA / TSR, tonemapping, bloom).
// gets IsNan / Select before the write. Missing bool types are declared and a null constant per
// guarded type added before the first function. NULL when nothing is guarded or the module is not one this understands
// (the caller keeps the original). Self-contained (no back-end state): tools/spirv_guard_check.py runs it over every
// shader of a pack and validates the result with spirv-val (build/ffrs_shaders.pack of 19 Dec 2026: 371 of its 384
// fragment / compute shaders rewritten, 4950 writes guarded, every one valid for vulkan1.2).
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static uint32_t *spirv_nan_guard(const uint32_t *w, uint64_t n, uint64_t *out_n, uint32_t *guarded) {
    enum { OP_UNDEF = 1, OP_EXT_INST = 12, OP_ENTRY_POINT = 15, OP_TYPE_BOOL = 20, OP_TYPE_FLOAT = 22, OP_TYPE_VECTOR = 23,
           OP_TYPE_IMAGE = 25, OP_TYPE_POINTER = 32, OP_CONSTANT = 43, OP_CONSTANT_COMPOSITE = 44, OP_CONSTANT_NULL = 46,
           OP_FUNCTION = 54, OP_VARIABLE = 59, OP_LOAD = 61, OP_STORE = 62, OP_ACCESS_CHAIN = 65,
           OP_IN_BOUNDS_ACCESS_CHAIN = 66, OP_PTR_ACCESS_CHAIN = 67, OP_VECTOR_SHUFFLE = 79, OP_COMPOSITE_CONSTRUCT = 80,
           OP_COMPOSITE_EXTRACT = 81, OP_COPY_OBJECT = 83, OP_IMAGE_SAMPLE_IMPLICIT_LOD = 87, OP_IMAGE_SAMPLE_EXPLICIT_LOD = 88,
           OP_IMAGE_FETCH = 95, OP_IMAGE_READ = 98, OP_IMAGE_WRITE = 99, OP_CONVERT_S_TO_F = 111, OP_CONVERT_U_TO_F = 112,
           OP_FCONVERT = 115, OP_BITCAST = 124, OP_FNEGATE = 127, OP_FADD = 129, OP_FSUB = 131, OP_FMUL = 133,
           OP_FDIV = 136, OP_FMOD = 141, OP_VECTOR_TIMES_SCALAR = 142, OP_DOT = 148, OP_IS_NAN = 156,
           OP_SELECT = 169, OP_PHI = 245, SC_OUTPUT = 3, EXEC_FRAGMENT = 4, EXEC_GLCOMPUTE = 5 };
    if (guarded) *guarded = 0;
    if (n < 6 || w[0] != 0x07230203u) return NULL;
    uint32_t bound = w[3];
    if (!bound || bound > (1u << 22)) return NULL;
    // per id: 1 = Output variable, 2 = pointer derived from one; the type of values and pointers (from the ops that
    // can feed a write); pointee of pointer types; vector component type and count; sampled type of image types
    uint8_t *outp = calloc(bound, 1);
    uint32_t *idtype = calloc(bound, 4), *pointee = calloc(bound, 4), *vcomp = calloc(bound, 4), *vcount = calloc(bound, 4),
             *sampled = calloc(bound, 4);
    // Some particle shaders store saturate(alpha) directly. A NaN input
    // can already have become opaque by the time the output is checked.
    uint32_t *sat_source = calloc(bound, sizeof *sat_source);
    uint32_t zero = 0, one = 0, glsl = 0;
    uint32_t *o = NULL;
    uint32_t bool_t = 0, f32 = 0, bvec[5] = {0}, nguard = 0, need_n = 0;
    uint64_t first_fn = 0;
    int frag = 0, comp = 0, ok = sat_source && outp && idtype && pointee && vcomp && vcount && sampled;
    uint32_t gtype[8] = {0}, gnull[8] = {0}, ngt = 0;   // guarded value types and their null constants
#define SG_FLOATY(t) ((t) && (t) < bound && f32 && ((t) == f32 || (vcomp[t] == f32 && vcount[t] >= 2 && vcount[t] <= 4)))
#define SG_NOTE(t)                                                                       \
    do {                                                                                 \
        uint32_t k_ = 0;                                                                 \
        if ((t) != f32) need_n |= 1u << vcount[t];                                       \
        while (k_ < ngt && gtype[k_] != (t)) k_++;                                       \
        if (k_ == ngt) {                                                                 \
            if (ngt == 8) ok = 0;                                                        \
            else gtype[ngt++] = (t);                                                     \
        }                                                                                \
        nguard++;                                                                        \
    } while (0)
    for (uint64_t i = 5; ok && i < n;) {
        uint32_t op = w[i] & 0xffff, l = w[i] >> 16;
        if (!l || i + l > n) { ok = 0; break; }
        const uint32_t *a = w + i + 1;
        if (op == 11 && l == 6 && !memcmp(a + 1, "GLSL.std.450", 13)) glsl = a[0];
        if (op == OP_CONSTANT && l == 4 && f32 && a[0] == f32) {
            if (!a[2]) zero = a[1];
            if (a[2] == 0x3f800000u) one = a[1];
        }
        if (op == OP_EXT_INST && l == 8 && frag && a[0] == f32 && a[1] < bound &&
            glsl && a[2] == glsl && a[3] == 43 && a[5] == zero && a[6] == one)
            sat_source[a[1]] = a[4];
        switch (op) {
        case OP_ENTRY_POINT:
            if (l >= 2 && a[0] == EXEC_FRAGMENT) frag = 1;
            if (l >= 2 && a[0] == EXEC_GLCOMPUTE) comp = 1;
            break;
        case OP_TYPE_BOOL: if (l >= 2) bool_t = a[0]; break;
        case OP_TYPE_FLOAT: if (l >= 3 && a[1] == 32 && a[0] < bound) f32 = a[0]; break;
        case OP_TYPE_VECTOR:
            if (l >= 4 && a[0] < bound) {
                vcomp[a[0]] = a[1], vcount[a[0]] = a[2];
                if (bool_t && a[1] == bool_t && a[2] >= 2 && a[2] <= 4) bvec[a[2]] = a[0];
            }
            break;
        case OP_TYPE_IMAGE: if (l >= 3 && a[0] < bound) sampled[a[0]] = a[1]; break;
        case OP_TYPE_POINTER: if (l >= 4 && a[0] < bound) pointee[a[0]] = a[2]; break;
        case OP_VARIABLE:
            if (l >= 4 && a[1] < bound) {
                idtype[a[1]] = a[0];
                if (a[2] == SC_OUTPUT) outp[a[1]] = 1;
            }
            break;
        case OP_ACCESS_CHAIN: case OP_IN_BOUNDS_ACCESS_CHAIN: case OP_PTR_ACCESS_CHAIN:
            if (l >= 4 && a[1] < bound) {
                idtype[a[1]] = a[0];
                if (a[2] < bound && outp[a[2]]) outp[a[1]] = 2;
            }
            break;
        case OP_UNDEF: case OP_EXT_INST: case OP_CONSTANT: case OP_CONSTANT_COMPOSITE: case OP_CONSTANT_NULL: case OP_LOAD:
        case OP_VECTOR_SHUFFLE: case OP_COMPOSITE_CONSTRUCT: case OP_COMPOSITE_EXTRACT: case OP_COPY_OBJECT:
        case OP_IMAGE_SAMPLE_IMPLICIT_LOD: case OP_IMAGE_SAMPLE_EXPLICIT_LOD: case OP_IMAGE_FETCH: case OP_IMAGE_READ:
        case OP_CONVERT_S_TO_F: case OP_CONVERT_U_TO_F: case OP_FCONVERT: case OP_BITCAST: case OP_FNEGATE: case OP_FADD:
        case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FMOD: case OP_VECTOR_TIMES_SCALAR: case OP_DOT: case OP_SELECT:
        case OP_PHI:
            if (l >= 3 && a[1] < bound) idtype[a[1]] = a[0];   // (all of these: result type, result id)
            break;
        case OP_FUNCTION: if (!first_fn) first_fn = i; break;
        case OP_STORE:
            if (frag && l >= 3 && a[0] < bound && outp[a[0]] && idtype[a[0]] < bound) {
                uint32_t t = pointee[idtype[a[0]]];
                if (SG_FLOATY(t)) SG_NOTE(t);
            }
            break;
        case OP_IMAGE_WRITE:
            if ((frag || comp) && l >= 4 && a[0] < bound && a[2] < bound) {
                uint32_t it = idtype[a[0]], t = idtype[a[2]];
                if (it && it < bound && sampled[it] == f32 && SG_FLOATY(t)) SG_NOTE(t);
            }
            break;
        default: break;
        }
        i += l;
    }
    if (!ok || !(frag || comp) || !nguard || !first_fn) goto out;
    // new declarations: OpTypeBool, bool vectors, null constants
    uint32_t next = bound, decl[64], nd = 0;
    if (!bool_t) bool_t = next++, decl[nd++] = 2u << 16 | OP_TYPE_BOOL, decl[nd++] = bool_t;
    for (uint32_t c = 2; c <= 4; c++)
        if ((need_n >> c & 1) && !bvec[c]) {
            bvec[c] = next++;
            decl[nd++] = 4u << 16 | OP_TYPE_VECTOR, decl[nd++] = bvec[c], decl[nd++] = bool_t, decl[nd++] = c;
        }
    for (uint32_t k = 0; k < ngt; k++) {
        gnull[k] = next++;
        decl[nd++] = 3u << 16 | OP_CONSTANT_NULL, decl[nd++] = gtype[k], decl[nd++] = gnull[k];
    }
    // each guarded write grows by 2 instructions: 4 + 6 words
    o = malloc((n + nd + (uint64_t)nguard * 10 + 8) * 4);
    if (!o) goto out;
    uint64_t on = 5;
    memcpy(o, w, 5 * 4);
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, l = w[i] >> 16;
        const uint32_t *a = w + i + 1;
        if (i == first_fn) memcpy(o + on, decl, nd * 4), on += nd;
        uint32_t t = 0, vi = 0;   // the guarded value's type, its operand index in the instruction (words after the opcode)
        if (op == OP_STORE && frag && l >= 3 && a[0] < bound && outp[a[0]] && idtype[a[0]] < bound) t = pointee[idtype[a[0]]], vi = 1;
        else if (op == OP_IMAGE_WRITE && (frag || comp) && l >= 4 && a[0] < bound && a[2] < bound && idtype[a[0]] &&
                 idtype[a[0]] < bound && sampled[idtype[a[0]]] == f32)
            t = idtype[a[2]], vi = 2;
        uint32_t k = 0;
        if (vi && SG_FLOATY(t))
            while (k < ngt && gtype[k] != t) k++;
        if (vi && SG_FLOATY(t) && k < ngt) {
            uint32_t b = t == f32 ? bool_t : bvec[vcount[t]], v = a[vi];
            uint32_t isnan = next++, val = next++;
            o[on++] = 4u << 16 | OP_IS_NAN, o[on++] = b, o[on++] = isnan;
            o[on++] = v < bound && sat_source[v] ? sat_source[v] : v;
            o[on++] = 6u << 16 | OP_SELECT, o[on++] = t, o[on++] = val, o[on++] = isnan, o[on++] = gnull[k], o[on++] = v;
            memcpy(o + on, w + i, l * 4);
            o[on + 1 + vi] = val;   // (the write, its other operands kept)
            on += l;
            if (guarded) (*guarded)++;
            i += l;
            continue;
        }
        memcpy(o + on, w + i, l * 4), on += l;
        i += l;
    }
    o[3] = next;
    *out_n = on;
out:
#undef SG_FLOATY
#undef SG_NOTE
    free(sat_source);
    free(outp), free(idtype), free(pointee), free(vcomp), free(vcount), free(sampled);
    return o;
}
