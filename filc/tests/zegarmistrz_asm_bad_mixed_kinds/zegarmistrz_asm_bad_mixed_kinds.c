// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// A near-miss of the zegarmistrz section-label pattern: a xorl group
// followed by a movq group in the same statement. The pattern requires
// the whole statement to be all-movq groups or exactly the single xorl
// group (movq and xorl lines never mix, and the xorl shape is one group
// with one line), so the matcher must reject this and fall through to the
// generic validator, which rejects the asm, so running it panics with a
// filc safety error.
#include <stdint.h>
#include <stdfil.h>

volatile unsigned long long sink;

int main(void)
{
    unsigned xi = 7;
    unsigned long long x = 1;
    __asm__ __volatile__(
        "0:\n\t"
        ".pushsection .zegarmistrz_is_in,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 0b - .\n\t"
        ".popsection\n\t"
        "xorl %k0, %k0\n\t"
        "1:\n\t"
        ".pushsection .zegarmistrz_unpoison_int64,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 1b - .\n\t"
        ".popsection\n\t"
        "movq %q1, %q1"
        : "+r"(xi), "+r"(x));
    sink = xi + x;
    zprintf("should not get here\n");
    return 0;
}
