// Linux check of port/live/rt/x86_fault_addr.h (the data address of a faulting instruction, for shadPS4's si_addr =
// rip): 1. encodings with known registers (llvm-mc), 2. real faults: memcpy / memset / memmove / strlen / compiled
// loops into PROT_NONE pages, each fault's true address (Linux si_addr) against the decoded candidates.
//   clang-21 -O2 -march=btver2 -I port/live/rt tools/test_x86_fault_addr.c -o /tmp/t && /tmp/t
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#include "x86_fault_addr.h"

static int fails;

// ---- 1. encodings
static void expect(const char *name, const uint8_t *code, const uint64_t *mc, uint64_t want, int idx) {
    uint64_t c[4];
    int n = x86_fault_candidates(code, mc, c);
    int ok = idx < 0 ? n == 0 : (n > idx && c[idx] == want);   // idx -1: no address expected
    if (!ok) fails++;
    printf("%-5s %-34s n=%d c0=%#llx want %#llx\n", ok ? "ok" : "FAIL", name, n, n ? (unsigned long long)c[0] : 0ull,
           (unsigned long long)want);
}

static void encodings(void) {
    uint64_t mc[25] = {0};
    for (int r = 0; r < 16; r++) mc[X86_MC_SLOT[r]] = 0x100000000ull * (r + 1);   // rax 1<<32, rcx 2<<32, ...
    mc[20] = 0xdead;
    uint64_t rax = mc[7], rcx = mc[4], rbx = mc[8], rsp = mc[23], rbp = mc[9], rsi = mc[2], rdi = mc[1];
    uint64_t r8 = mc[5], r9 = mc[6], r12 = mc[12], r13 = mc[13], r14 = mc[14], r15 = mc[15];
#define T(name, want, idx, ...)                                    \
    do {                                                           \
        static const uint8_t b[] = {__VA_ARGS__, 0, 0, 0, 0, 0, 0}; \
        expect(name, b, mc, want, idx);                            \
    } while (0)
    T("push rax", rsp - 8, 0, 0x50);
    T("push [rax] (stack)", rsp - 8, 0, 0xff, 0x30);
    T("push [rax] (operand)", rax, 1, 0xff, 0x30);
    T("pop [rbx+8] (operand)", rbx + 8, 1, 0x8f, 0x43, 0x08);
    T("call [rcx+16]", rcx + 16, 1, 0xff, 0x51, 0x10);
    T("ret", rsp, 0, 0xc3);
    T("leave", rbp, 0, 0xc9);
    T("rep movsb (rdi)", rdi, 0, 0xf3, 0xa4);
    T("rep movsb (rsi)", rsi, 1, 0xf3, 0xa4);
    T("rep stosq", rdi, 0, 0xf3, 0x48, 0xab);
    T("lodsb", rsi, 0, 0xac);
    T("xlat", rbx + (rax & 0xff), 0, 0xd7);
    T("movabs rax, moffs", 0x123456789aull, 0, 0x48, 0xa1, 0x9a, 0x78, 0x56, 0x34, 0x12, 0x00, 0x00, 0x00);
    T("vmovups xmm0, [r12+r13*4+16]", r12 + r13 * 4 + 16, 0, 0xc4, 0x81, 0x78, 0x10, 0x44, 0xac, 0x10);
    T("vmovups [r8-32], ymm1", r8 - 32, 0, 0xc4, 0xc1, 0x7c, 0x11, 0x48, 0xe0);
    T("vmovdqu xmm3, [r9+rcx*8]", r9 + rcx * 8, 0, 0xc4, 0xc1, 0x7a, 0x6f, 0x1c, 0xc9);
    T("mov [rbx*2+64], eax", rbx * 2 + 64, 0, 0x89, 0x04, 0x5d, 0x40, 0x00, 0x00, 0x00);
    T("mov rdx, [r14*8+0x12345678]", r14 * 8 + 0x12345678, 0, 0x4a, 0x8b, 0x14, 0xf5, 0x78, 0x56, 0x34, 0x12);
    T("add dword [r13], 1", r13, 0, 0x41, 0x83, 0x45, 0x00, 0x01);
    T("mov byte [rsp+7], 5", rsp + 7, 0, 0xc6, 0x44, 0x24, 0x07, 0x05);
    T("mov ecx, [eax+ebx*4] (addr32)", (uint32_t)(rax + rbx * 4), 0, 0x67, 0x8b, 0x0c, 0x98);
    T("cmpxchg16b [rdi]", rdi, 0, 0x48, 0x0f, 0xc7, 0x0f);
    T("pextrb [rsi+5], xmm1, 3", rsi + 5, 0, 0x66, 0x0f, 0x3a, 0x14, 0x4e, 0x05, 0x03);
    T("extrq xmm2 (no memory)", 0, -1, 0x66, 0x0f, 0x78, 0xc2, 0x04, 0x08);
    T("movntsd [rdx], xmm0", mc[3], 0, 0xf2, 0x0f, 0x2b, 0x02);
    T("fld qword [rbp+24]", rbp + 24, 0, 0xdd, 0x45, 0x18);
    T("vpextrq [r15], xmm4, 1", r15, 0, 0xc4, 0xc3, 0xf9, 0x16, 0x27, 0x01);
    T("mov rax, fs:[40] (none)", 0, -1, 0x64, 0x48, 0x8b, 0x04, 0x25, 0x28, 0x00, 0x00, 0x00);
    T("mov eax, [rip+256] (none)", 0, -1, 0x8b, 0x05, 0x00, 0x01, 0x00, 0x00);
}

// ---- 2. real faults
static uint8_t *g_arena;
static size_t g_pg, g_len;
static long g_faults, g_matched, g_undecoded, g_wrong;

static void on_segv(int sig, siginfo_t *si, void *uc_) {
    (void)sig;
    ucontext_t *uc = uc_;
    greg_t *g = uc->uc_mcontext.gregs;
    uint64_t mc[25] = {0};
    mc[1] = g[REG_RDI], mc[2] = g[REG_RSI], mc[3] = g[REG_RDX], mc[4] = g[REG_RCX], mc[5] = g[REG_R8];
    mc[6] = g[REG_R9], mc[7] = g[REG_RAX], mc[8] = g[REG_RBX], mc[9] = g[REG_RBP], mc[10] = g[REG_R10];
    mc[11] = g[REG_R11], mc[12] = g[REG_R12], mc[13] = g[REG_R13], mc[14] = g[REG_R14], mc[15] = g[REG_R15];
    mc[20] = g[REG_RIP], mc[23] = g[REG_RSP];
    uint64_t a = (uint64_t)si->si_addr, page = a & ~(uint64_t)(g_pg - 1);
    if (a < (uint64_t)g_arena || a >= (uint64_t)g_arena + g_len) {
        static const char m[] = "fault outside the arena\n";
        write(2, m, sizeof m - 1);
        _exit(3);
    }
    uint64_t c[4];
    int n = x86_fault_candidates((const uint8_t *)g[REG_RIP], mc, c);
    int hit = 0;
    for (int i = 0; i < n; i++)
        if ((c[i] & ~(uint64_t)(g_pg - 1)) == page || ((c[i] + 31) & ~(uint64_t)(g_pg - 1)) == page) hit = 1;
    g_faults++;
    if (hit) g_matched++;
    else if (!n) g_undecoded++;
    else {
        g_wrong++;
        if (g_wrong <= 5) {
            const uint8_t *p = (const uint8_t *)g[REG_RIP];
            fprintf(stderr, "WRONG at %p: %02x %02x %02x %02x %02x %02x %02x %02x, fault %#llx, c0 %#llx (n %d)\n", (void *)p,
                    p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], (unsigned long long)a, (unsigned long long)c[0], n);
        }
    }
    mprotect((void *)page, g_pg, PROT_READ | PROT_WRITE);
}

__attribute__((noinline)) static void loop_u64(uint64_t *d, const uint32_t *idx, int n) {
    for (int i = 0; i < n; i++) d[idx[i]] = (uint64_t)i * 0x9e3779b97f4a7c15ull;
}
__attribute__((noinline)) static uint64_t loop_sum(const uint8_t *s, size_t n, size_t stride) {
    uint64_t t = 0;
    for (size_t i = 0; i < n; i += stride) t += s[i] + (uint64_t)s[i + 1] * 3;
    return t;
}
typedef struct { uint64_t a, b; float f[6]; uint16_t h; } Rec;
__attribute__((noinline)) static void loop_rec(Rec *r, int n) {
    for (int i = 0; i < n; i++) r[i] = (Rec){(uint64_t)i, (uint64_t)i * 7, {1, 2, 3, 4, 5, (float)i}, (uint16_t)i};
}

int main(void) {
    encodings();
    g_pg = (size_t)sysconf(_SC_PAGESIZE);
    g_len = 512 * g_pg;
    g_arena = mmap(NULL, g_len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    struct sigaction sa = {0};
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &sa, NULL);
    static uint8_t src[1 << 20];
    static uint32_t idx[4096];
    for (size_t i = 0; i < sizeof src; i++) src[i] = (uint8_t)(i * 131 + 7);
    srand(12345);
    uint64_t sink = 0;
    for (int round = 0; round < 400; round++) {
        mprotect(g_arena, g_len, PROT_NONE);
        size_t off = (size_t)rand() % (g_len / 2), len = 1 + (size_t)rand() % (g_len / 4);
        switch (round % 7) {
        case 0: memcpy(g_arena + off, src + rand() % 1000, len < sizeof src - 1000 ? len : 4096); break;
        case 1: memset(g_arena + off, round, len); break;
        case 2: memmove(g_arena + off, g_arena + off + 1 + rand() % 100, len / 2); break;
        case 3:
            memset(g_arena + off, 'x', len), g_arena[off + len - 1] = 0;
            mprotect(g_arena, g_len, PROT_NONE);
            sink += strlen((const char *)g_arena + off);
            break;
        case 4:
            for (int i = 0; i < 4096; i++) idx[i] = (uint32_t)(rand() % (g_len / 8 - 1));
            loop_u64((uint64_t *)g_arena, idx, 4096);
            break;
        case 5: sink += loop_sum(g_arena + off, len, 1 + (size_t)rand() % 64); break;
        case 6: loop_rec((Rec *)(g_arena + (off & ~7ul)), (int)(len / sizeof(Rec))); break;
        }
    }
    printf("real faults: %ld, decoded to the faulting page %ld, undecoded %ld, wrong %ld (sink %llu)\n", g_faults,
           g_matched, g_undecoded, g_wrong, (unsigned long long)(sink & 1));
    printf("%s\n", fails == 0 && g_wrong == 0 && g_undecoded == 0 ? "PASS" : "FAIL");
    return fails || g_wrong || g_undecoded;
}
