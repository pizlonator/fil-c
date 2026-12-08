#include <stdio.h>
#include <stdlib.h>

/* .2d load at base+4: in bounds, but 4 mod 8 — the 8-byte element
   alignment must still fire (the compiler's rule for the same access).
   Only ld2d runs, and it traps first; the single-register .1d form is
   pinned separately by sarcasm-ld1d-elem-align-arm. */
void ld2d(void* p);

int main()
{
    static char buf[32] __attribute__((aligned(16)));
    printf("expect trap:\n");
    fflush(stdout);
    ld2d(buf + 4);
    printf("SHOULD NOT PRINT\n");
    return 0;
}
