/* Extern globals with `//! global ptr` (arm64): the adrp materializes the
   getter's flight pointer and the accesses through it are ordinary checked
   accesses. lea/index form, direct form (with an ALU-derived +12), and a
   store through the seeded pointer. */
#include <stdio.h>
long arm_lea(long i);
long arm_direct(void);
void arm_store(long i, long v);
extern int g[4];
int main()
{
    long s = 0;
    for (long i = 0; i < 4; i++) s += arm_lea(i);
    if (s != 1000) {
        printf("FAIL arm_lea\n");
        return 1;
    }
    if (arm_direct() != 700) {
        printf("FAIL arm_direct\n");
        return 1;
    }
    arm_store(1, 999);
    if (g[1] != 999) {
        printf("FAIL arm_store\n");
        return 1;
    }
    printf("extern arm ok\n");
    return 0;
}
