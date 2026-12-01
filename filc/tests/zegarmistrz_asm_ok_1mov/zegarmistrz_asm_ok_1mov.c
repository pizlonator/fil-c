// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// The raw zegarmistrz_unpoison_int64 shape: ONE label group plus ONE movq
// self-move, one "+r" unsigned long long operand, no clobbers. The matcher
// allowlists this shape, so the asm compiles to a verbatim self-move and
// natively the value round-trips unchanged.
#include <stdint.h>
#include <stdfil.h>

int main(void)
{
    unsigned long long x = 42;
    __asm__ __volatile__(
        "0:\n\t"
        ".pushsection .zegarmistrz_unpoison_int64,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 0b - .\n\t"
        ".popsection\n\t"
        "movq %q0, %q0"
        : "+r"(x));
    ZASSERT(x == 42);
    zprintf("zegarmistrz-asm-ok-1mov\n");
    return 0;
}
