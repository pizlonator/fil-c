// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// The raw zegarmistrz_poison_range shape: ONE label group plus THREE movq
// self-moves, three "+r" unsigned long long operands, and a "memory"
// clobber (the header's ptr/size/flags argument self-move run). The
// matcher allowlists this shape, so the asm compiles to verbatim
// self-moves and natively every value passes through unchanged.
#include <stdint.h>
#include <stdfil.h>

int main(void)
{
    unsigned long long p = 0x1234;
    unsigned long long s = 5678;
    unsigned long long f = 0x2c;
    __asm__ __volatile__(
        "0:\n\t"
        ".pushsection .zegarmistrz_poison_range,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 0b - .\n\t"
        ".popsection\n\t"
        "movq %q0, %q0\n\t"
        "movq %q1, %q1\n\t"
        "movq %q2, %q2"
        : "+r"(p), "+r"(s), "+r"(f)
        :
        : "memory");
    ZASSERT(p == 0x1234);
    ZASSERT(s == 5678);
    ZASSERT(f == 0x2c);
    zprintf("zegarmistrz-asm-ok-3movs\n");
    return 0;
}
