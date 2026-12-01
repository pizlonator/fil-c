// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// A near-miss of the zegarmistrz section-label pattern: the xorl
// self-xor shape with an unsigned long long (i64) "+r" operand. The
// pattern pins the xorl shape to 32-bit integer operands (movq is the
// 64-bit shape), so the matcher must reject this and fall through to the
// generic validator, which rejects the asm, so running it panics with a
// filc safety error.
#include <stdint.h>
#include <stdfil.h>

volatile unsigned long long sink;

int main(void)
{
    unsigned long long x = 1;
    __asm__ __volatile__(
        "0:\n\t"
        ".pushsection .zegarmistrz_is_in,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 0b - .\n\t"
        ".popsection\n\t"
        "xorl %k0, %k0"
        : "+r"(x)
        :
        : "cc");
    sink = x;
    zprintf("should not get here\n");
    return 0;
}
