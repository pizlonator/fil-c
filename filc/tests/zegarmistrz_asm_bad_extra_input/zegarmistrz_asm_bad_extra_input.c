// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// A near-miss of the zegarmistrz section-label pattern: the one-self-move
// shape plus an extra plain "r" input operand. The pattern matcher
// requires exactly the "+r" shape -- one register output with exactly one
// matching input per self-move, nothing else -- so it must reject this
// and fall through to the generic validator, which rejects the asm, so
// running it panics with a filc safety error.
#include <stdint.h>
#include <stdfil.h>

volatile unsigned long long sink;

int main(void)
{
    unsigned long long x = 1;
    unsigned long long y = 2;
    __asm__ __volatile__(
        "0:\n\t"
        ".pushsection .zegarmistrz_unpoison_int64,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 0b - .\n\t"
        ".popsection\n\t"
        "movq %q0, %q0"
        : "+r"(x)
        : "r"(y));
    sink = x + y;
    zprintf("should not get here\n");
    return 0;
}
