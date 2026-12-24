#include "cpu.h"

extern void f_70000e3c30(Cpu *);
extern void f_70000e6b58(Cpu *);

extern void f_700010aaf8(Cpu *);

volatile int g_fnprof;
void fnprof_hit(uint64_t address, uint64_t lr, uint64_t x0) {
    (void)address;
    (void)lr;
    (void)x0;
}

extern void f_700040d2b8(Cpu *);
extern void f_7000025488(Cpu *);

static unsigned dispatch_count;
void rt_dispatch(Cpu *cpu) {
    if (cpu->pc == 0x70000e3c30ull) {
        ++dispatch_count;
        f_70000e3c30(cpu);
    }
}

static int check_calls(void) {
    _Alignas(16) uint64_t stack[16] = {0};
    uint64_t object[16] = {0}, vtable[19] = {0};
    const uintptr_t top = (uintptr_t)(stack + 16);
    Cpu cpu = {0};
    cpu.sp = top;
    cpu.x[19] = 19;
    cpu.x[29] = 29;
    cpu.x[30] = 0x400000;
    cpu.x[0] = (uintptr_t)object;
    ((uint8_t *)object)[0x70] = 0x39;
    f_700040d2b8(&cpu);
    if (cpu.sp != top || cpu.x[19] != 19 || cpu.x[29] != 29 || cpu.x[30] != 0x400000 ||
        cpu.x[0] != (uintptr_t)object || object[6] != 0x39 || object[7] != 0x8001000000000ull ||
        stack[12] != 29 || stack[13] != 0x400000 || stack[14] != 19) return 1;
    memset(stack, 0, sizeof(stack));
    object[0] = (uintptr_t)vtable;
    vtable[18] = 0x70000e3c30ull;
    cpu.x[1] = 0;
    dispatch_count = 0;
    f_7000025488(&cpu);
    if (dispatch_count != 1 || cpu.x[0] != 0 || cpu.sp != top || cpu.x[29] != 29 ||
        cpu.x[30] != 0x400000 || cpu.x[19] != 19 || stack[14] != 29 ||
        stack[15] != 0x400000 || stack[11] != (uintptr_t)&stack[13] || stack[12] != 1) return 2;
    return 0;
}

void ff_probe(char *text) {
    Cpu cpu = {0};
    uint32_t fields[41] = {0};
    f_70000e3c30(&cpu);
    if (cpu.x[0] != 4) {
        strcpy(text, "FAIL: FF constant return");
        return;
    }
    fields[40] = 0xc0decafeu;
    cpu.x[0] = (uintptr_t)fields;
    f_70000e6b58(&cpu);
    if (cpu.x[0] != fields[40]) {
        strcpy(text, "FAIL: FF memory read");
        return;
    }
    uint32_t source[4] = {0};
    uint32_t words[3] = {1, 0, 2};
    uint8_t bytes[3] = {3, 0, 4};
    source[2] = 0x81234567u;
    ((uint8_t *)source)[12] = 0xa5;
    cpu.x[0] = (uintptr_t)source;
    cpu.x[1] = (uintptr_t)&words[1];
    cpu.x[2] = (uintptr_t)&bytes[1];
    f_700010aaf8(&cpu);
    if (words[1] != source[2] || bytes[1] != 0xa5 || cpu.x[8] != 0xa5) {
        strcpy(text, "FAIL: FF copy result");
    } else if (words[0] != 1 || words[2] != 2 || bytes[0] != 3 || bytes[2] != 4) {
        strcpy(text, "FAIL: FF write bounds");
    } else {
        int result = check_calls();
        strcpy(text, result == 1 ? "FAIL: direct call" :
                     result == 2 ? "FAIL: indirect call" : "PASS: FF calls and returns");
    }
}
