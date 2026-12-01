// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// A near-miss of the zegarmistrz section-label pattern: a foreign `nop`
// instruction is interleaved between the two self-moves of the group. The
// pattern matcher requires the group's instruction lines to be
// consecutive self-moves, so it must reject this and fall through to the
// generic validator, which rejects the asm, so running it panics with a
// filc safety error.
#include <stdint.h>
#include <stdfil.h>

volatile unsigned long long sink;

int main(void)
{
    unsigned long long a = 1;
    unsigned long long b = 2;
    __asm__ __volatile__(
        "0:\n\t"
        ".pushsection .zegarmistrz_x,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 0b - .\n\t"
        ".popsection\n\t"
        "movq %q0, %q0\n\t"
        "nop\n\t"
        "movq %q1, %q1"
        : "+r"(a), "+r"(b));
    sink = a + b;
    zprintf("should not get here\n");
    return 0;
}
