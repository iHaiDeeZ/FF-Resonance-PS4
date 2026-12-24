// Depth-only mesh vertex programs 200b61afdb0aec7d and c01f6bdf09af3a15.
// Their only per-object input is c4[0..5]. Address six vec4s per instance in the
// same block. Reject any other module before referring to its numeric IDs.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
static uint32_t *batch_depth_vs(const uint32_t *w, uint64_t n, uint64_t *out_words) {
    int solid = n == 1503 && w[3] == 233;
    if (!solid && (n != 1916 || w[3] != 309)) return NULL;
    uint32_t hash = 2166136261u;
    for (uint64_t i = 0; i < n; i++) hash = (hash ^ w[i]) * 16777619u;
    if (hash != (solid ? 0xd23d5609u : 0x7dcbd6aau)) return NULL;
    uint32_t *out = malloc((n + 160) * sizeof *out);
    if (!out) return NULL;
    memcpy(out, w, 20);
    uint32_t j = 5, next = w[3], ptr = next++, input = next++, stride = next++, base = 0;
    int decorated = 0, accesses = 0;
    for (uint64_t i = 5; i < n;) {
        uint32_t len = w[i] >> 16, op = w[i] & 65535;
        if (!len || len > n - i || j + len + 24 > n + 160) goto fail;
        if (op == 71 && !decorated) {
            out[j++] = (4u << 16) | 71; out[j++] = input;
            out[j++] = 11; out[j++] = 43; // BuiltIn InstanceIndex
            decorated = 1;
        }
        if (op == 54) {
            out[j++] = (4u << 16) | 32; out[j++] = ptr; out[j++] = 1; out[j++] = 6;
            out[j++] = (4u << 16) | 59; out[j++] = ptr; out[j++] = input; out[j++] = 1;
            out[j++] = (4u << 16) | 43; out[j++] = 6; out[j++] = stride; out[j++] = 6;
        }
        if (op == 65 && len == 7 && w[i+3] == 21) {
            if (!base) {
                uint32_t idx = next++;
                out[j++] = (4u << 16) | 61; out[j++] = 6; out[j++] = idx; out[j++] = input;
                base = next++;
                out[j++] = (5u << 16) | 132; out[j++] = 6; out[j++] = base;
                out[j++] = idx; out[j++] = stride;
            }
            uint32_t row = next++;
            out[j++] = (5u << 16) | 128; out[j++] = 6; out[j++] = row;
            out[j++] = base; out[j++] = w[i+5];
            memcpy(out+j,w+i,len*4);
            out[j+5] = row;
            j += len;
            accesses++;
        } else {
            memcpy(out+j,w+i,len*4);
            if (op == 15) { out[j] += 1u << 16; out[j+len] = input; j++; }
            j += len;
        }
        i += len;
    }
    if (accesses != (solid ? 15 : 16) || !decorated) goto fail;
    out[3] = next;
    *out_words = j;
    return out;
fail:
    free(out);
    return NULL;
}

