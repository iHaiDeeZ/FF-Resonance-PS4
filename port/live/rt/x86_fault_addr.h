// The data address of a faulting x86-64 instruction, from its bytes and registers, for hosts that report the
// instruction's address as the fault address: shadPS4 on Windows passes si_addr = rip for every exception
// (src/core/signals.cpp, SignalHandler), so platform_ps4.c's lazy backing would not know which page to back.
// x86_fault_candidates gives the addresses the instruction can access: its ModRM memory operand (legacy, REX, VEX
// encodings; maps 0F, 0F38, 0F3A) and the implicit ones (push / pop / call / ret / leave: the stack; movs, stos,
// lods, scas, cmps: rdi / rsi; xlat; moffs). Not decoded (0 candidates): RIP-relative operands (the eboot's own data,
// never lazily backed), fs / gs-relative ones, EVEX, VSIB gathers. An access can straddle two pages: the caller tries
// the page of address + 31 too (the widest Jaguar access, a ymm register, is 32 bytes).
// Registers are the FreeBSD amd64 mcontext as 64-bit slots counted from mc_onstack (rdi 1 .. r15 15, rip 20, rsp 23).
// tools/test_x86_fault_addr.c checks it against Linux's true fault addresses.
#pragma once
#include <stdint.h>
#include <string.h>

// mcontext slot of x86 register 0..15 (rax rcx rdx rbx rsp rbp rsi rdi r8..r15)
static const uint8_t X86_MC_SLOT[16] = {7, 4, 3, 8, 23, 9, 2, 1, 5, 6, 10, 11, 12, 13, 14, 15};
enum { X86_MC_RBP = 9, X86_MC_RBX = 8, X86_MC_RAX = 7, X86_MC_RSI = 2, X86_MC_RDI = 1, X86_MC_RSP = 23 };

// 1-byte opcodes with a ModRM byte (64-bit mode; C4 / C5 / 62 are VEX / EVEX and handled before this table)
static int x86_map0_modrm(uint8_t op) {
    if (op < 0x40) return (op & 7) < 4;   // the ALU block 00-3F: xx0-xx3 have one (06/07/... are invalid in 64-bit)
    switch (op) {
    case 0x63: case 0x69: case 0x6b:
    case 0xc0: case 0xc1: case 0xc6: case 0xc7:
    case 0xd0: case 0xd1: case 0xd2: case 0xd3:
    case 0xf6: case 0xf7: case 0xfe: case 0xff: return 1;
    }
    if (op >= 0x80 && op <= 0x8f) return 1;
    if (op >= 0xd8 && op <= 0xdf) return 1;   // x87
    return 0;
}

// 0F-map opcodes without one
static int x86_map1_no_modrm(uint8_t op) {
    switch (op) {
    case 0x05: case 0x06: case 0x07: case 0x08: case 0x09: case 0x0b: case 0x0e:
    case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35: case 0x37:
    case 0x77: case 0xa0: case 0xa1: case 0xa2: case 0xa8: case 0xa9: case 0xaa: return 1;
    }
    return (op >= 0x80 && op <= 0x8f) || (op >= 0xc8 && op <= 0xcf);
}

// Up to 4 addresses the instruction at p may have faulted on; returns how many.
static inline int x86_fault_candidates(const uint8_t *p, const uint64_t *mc, uint64_t out[4]) {
    int n = 0, seg = 0, asz32 = 0, rex_b = 0, rex_x = 0, map = 0, modrm = 0;
    const uint64_t rsp = mc[X86_MC_RSP];
    for (int i = 0; i < 14; i++, p++) {   // legacy prefixes
        uint8_t b = *p;
        if (b == 0x64 || b == 0x65) seg = 1;
        else if (b == 0x67) asz32 = 1;
        else if (!(b == 0xf0 || b == 0xf2 || b == 0xf3 || b == 0x2e || b == 0x36 || b == 0x3e || b == 0x26 || b == 0x66))
            break;
    }
    if ((*p & 0xf0) == 0x40) {   // REX
        rex_b = *p & 1;
        rex_x = (*p >> 1) & 1;
        p++;
    }
    uint8_t op = *p++;
    if (op == 0xc5) {   // 2-byte VEX: R vvvv L pp; map 0F
        p++;
        map = 1, modrm = 1;
        op = *p++;
    } else if (op == 0xc4) {   // 3-byte VEX: R X B mmmmm, W vvvv L pp
        rex_x = !((p[0] >> 6) & 1);
        rex_b = !((p[0] >> 5) & 1);
        map = p[0] & 0x1f;
        p += 2;
        if (map < 1 || map > 3) return 0;
        modrm = 1;
        op = *p++;
    } else if (op == 0x62) {
        return 0;   // EVEX (no AVX-512 on the Jaguar)
    } else if (op == 0x0f) {
        op = *p++;
        if (op == 0x38) map = 2, op = *p++, modrm = 1;
        else if (op == 0x3a) map = 3, op = *p++, modrm = 1;
        else map = 1, modrm = !x86_map1_no_modrm(op);
    } else {
        switch (op) {   // implicit memory operands
        case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
        case 0x68: case 0x6a: case 0x9c: case 0xe8:
            out[n++] = rsp - 8;
            return n;
        case 0x58: case 0x59: case 0x5a: case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f:
        case 0x9d: case 0xc2: case 0xc3:
            out[n++] = rsp;
            return n;
        case 0xc9:   // leave: mov rsp, rbp; pop rbp
            out[n++] = mc[X86_MC_RBP];
            return n;
        case 0xa4: case 0xa5: case 0xa6: case 0xa7:   // movs, cmps
            out[n++] = mc[X86_MC_RDI];
            out[n++] = mc[X86_MC_RSI];
            return n;
        case 0xaa: case 0xab: case 0xae: case 0xaf:   // stos, scas
            out[n++] = mc[X86_MC_RDI];
            return n;
        case 0xac: case 0xad:   // lods
            out[n++] = mc[X86_MC_RSI];
            return n;
        case 0xd7:   // xlat
            out[n++] = mc[X86_MC_RBX] + (mc[X86_MC_RAX] & 0xff);
            return n;
        case 0xa0: case 0xa1: case 0xa2: case 0xa3: {   // mov al/eax, moffs
            if (seg) return 0;
            uint64_t a = 0;
            memcpy(&a, p, asz32 ? 4 : 8);
            out[n++] = a;
            return n;
        }
        }
        modrm = x86_map0_modrm(op);
    }
    if (!modrm) return n;
    if (map == 1 && op == 0x77) return n;                 // vzeroupper / emms: no ModRM, no memory
    if (map == 2 && op >= 0x90 && op <= 0x93) return n;   // gathers: VSIB, a vector index
    uint8_t m = *p++;
    int mod = m >> 6, reg = (m >> 3) & 7, rm = m & 7;
    if (map == 0 && op == 0xff && (reg == 2 || reg == 6)) out[n++] = rsp - 8;   // call / push r/m
    if (map == 0 && op == 0x8f) out[n++] = rsp;                                 // pop r/m
    if (mod == 3 || seg) return n;
    uint64_t ea = 0;
    if (rm == 4) {
        uint8_t s = *p++;
        int idx = ((s >> 3) & 7) | (rex_x << 3), base = (s & 7) | (rex_b << 3);
        if (idx != 4) ea += mc[X86_MC_SLOT[idx]] << (s >> 6);
        if ((s & 7) == 5 && mod == 0) {
            int32_t d;
            memcpy(&d, p, 4);
            p += 4;
            ea += (uint64_t)(int64_t)d;
        } else {
            ea += mc[X86_MC_SLOT[base]];
        }
    } else if (rm == 5 && mod == 0) {
        return n;   // RIP-relative
    } else {
        ea += mc[X86_MC_SLOT[rm | (rex_b << 3)]];
    }
    if (mod == 1) {
        ea += (uint64_t)(int64_t)(int8_t)*p;
    } else if (mod == 2) {
        int32_t d;
        memcpy(&d, p, 4);
        ea += (uint64_t)(int64_t)d;
    }
    if (asz32) ea &= 0xffffffffu;
    out[n++] = ea;
    return n;
}
