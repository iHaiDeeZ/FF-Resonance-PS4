// Linux check of elf_loader.c: the PS4 kernel calls are backed by mmap, and the PS4's
// write-then-execute rule is enforced (a page that is ever made executable must not be
// writable at the same time).
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>

#include "host_direct_shim.c"

int record_status(const char *stage, int value) {
    printf("%s 0x%08x\n", stage, (unsigned)value);
    return value;
}
void ff_loader_test(char *text);

int main(void) {
    char text[32] = {0};
    ff_loader_test(text);
    puts(text);
    return strcmp(text, "PASS: loader ran blob") != 0;
}
