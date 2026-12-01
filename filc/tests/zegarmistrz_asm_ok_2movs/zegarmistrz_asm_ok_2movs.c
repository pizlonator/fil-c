// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// The raw zegarmistrz_unpoison_range shape: ONE label group plus TWO movq
// self-moves, two "+r" unsigned long long operands, and a "memory"
// clobber. The matcher allowlists this shape, so the asm compiles to
// verbatim self-moves and natively both values pass through unchanged.
#include <stdint.h>
#include <stdfil.h>

int main(void)
{
    unsigned long long p = 0x9999;
    unsigned long long s = 64;
    __asm__ __volatile__(
        "0:\n\t"
        ".pushsection .zegarmistrz_unpoison_range,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 0b - .\n\t"
        ".popsection\n\t"
        "movq %q0, %q0\n\t"
        "movq %q1, %q1"
        : "+r"(p), "+r"(s)
        :
        : "memory");
    ZASSERT(p == 0x9999);
    ZASSERT(s == 64);
    zprintf("zegarmistrz-asm-ok-2movs\n");
    return 0;
}
