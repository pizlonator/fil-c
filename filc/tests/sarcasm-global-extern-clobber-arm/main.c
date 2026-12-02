/* The getter is an injected call: every GPR and v-register value live across
   a `//! global ptr` materialization must survive it. */
#include <stdio.h>
#include <stdint.h>
long clobber(void);
int main()
{
    uint32_t want32 = (uint32_t)(1000 + 2000) + 0x11223344u + 0x55667788u
        + 0x99aabbccu + 0xdeadbeefu + 0x0ddc0ffeu;
    long want = (long)want32 + 11 + 22 + 33 + 44 + 55 + 66 + 77 + 88 + 99 + 110;
    long got = clobber();
    if (got != want) {
        printf("FAIL: got %ld, want %ld\n", got, want);
        return 1;
    }
    printf("extern-clobber arm ok\n");
    return 0;
}
