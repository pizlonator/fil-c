#include <stdio.h>

/* The exported table, read from C through the extern (the getter contract). */
extern const unsigned int myconsts[4];
unsigned int f(long idx);

int main(void)
{
    for (long i = 0; i < 4; i++) {
        unsigned int via_asm = f(i);
        unsigned int via_c = myconsts[i];
        if (via_asm != via_c) {
            printf("FAIL idx=%ld: asm=%08x c=%08x\n", i, via_asm, via_c);
            return 1;
        }
        if (via_c != (unsigned int)(0x11111111u + 0x11111111u * (unsigned)i)) {
            printf("FAIL idx=%ld: value=%08x\n", i, via_c);
            return 1;
        }
    }
    printf("global export arm ok\n");
    return 0;
}
