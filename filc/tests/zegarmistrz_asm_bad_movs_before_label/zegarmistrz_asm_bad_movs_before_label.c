// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// A near-miss of the zegarmistrz section-label pattern: the self-moves
// come first and the label group trails at the end. The pattern matcher
// requires the statement to consist of label groups, each starting with a
// numeric label definition, so it must reject this and fall through to
// the generic validator, which rejects the asm, so running it panics with
// a filc safety error.
#include <stdint.h>
#include <stdfil.h>

volatile unsigned long long sink;

int main(void)
{
    unsigned long long a = 1;
    unsigned long long b = 2;
    __asm__ __volatile__(
        "movq %q0, %q0\n\t"
        "0:\n\t"
        ".pushsection .zegarmistrz_x,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 0b - .\n\t"
        ".popsection\n\t"
        "movq %q0, %q0"
        : "+r"(a), "+r"(b));
    sink = a + b;
    zprintf("should not get here\n");
    return 0;
}
