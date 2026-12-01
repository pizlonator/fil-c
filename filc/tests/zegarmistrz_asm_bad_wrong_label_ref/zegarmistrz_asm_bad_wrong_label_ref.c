// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// A near-miss of the zegarmistrz section-label pattern: the group defines
// label `0:` but its .long back-references `1b`, a label that does not
// exist before the reference. The pattern matcher requires the .long to
// back-reference the same label the group defines, so it must reject this
// and fall through to the generic validator, which rejects the asm, so
// running it panics with a filc safety error.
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
        ".long 1b - .\n\t"
        ".popsection\n\t"
        "movq %q0, %q0"
        : "+r"(x));
    sink = x;
    zprintf("should not get here\n");
    return 0;
}
