#include <stdio.h>
#include <string.h>
int record_status(const char *stage, int value) {
    printf("%s 0x%08x\n", stage, (unsigned)value);
    return value;
}
extern void ff_init_probe(char *);
int main(int argc, char **argv) {
    char text[32]={0};
    ff_init_probe(text);
    puts(text);
    return argc!=2 || strcmp(text,argv[1])!=0;
}
