// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// A near-miss of the zegarmistrz section-label pattern: the .popsection
// line is missing, so the group is only four lines and the self-move
// would be emitted into the pushed section. The pattern matcher requires
// the exact five-line group, so it must reject this and fall through to
// the generic validator, which rejects the asm, so running it panics with
// a filc safety error.
#include <stdint.h>
#include <stdfil.h>

volatile unsigned long long sink;

int main(void)
{
    unsigned long long x = 1;
    __asm__ __volatile__(
        "0:\n\t"
        ".pushsection .zegarmistrz_x,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 0b - .\n\t"
        "movq %q0, %q0"
        : "+r"(x));
    sink = x;
    zprintf("should not get here\n");
    return 0;
}
