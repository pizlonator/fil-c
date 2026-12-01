// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// The three-self-move shape with the operand placeholders permuted across
// the mov lines: %q2, %q0, %q1 instead of %q0, %q1, %q2. The matcher's
// bijection rule only requires that each placeholder is used exactly once
// across the statement -- it does not care about the order of the mov
// lines -- so this is accepted and each value passes through unchanged.
#include <stdint.h>
#include <stdfil.h>

int main(void)
{
    unsigned long long a = 11;
    unsigned long long b = 22;
    unsigned long long c = 33;
    __asm__ __volatile__(
        "0:\n\t"
        ".pushsection .zegarmistrz_reordered,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 0b - .\n\t"
        ".popsection\n\t"
        "movq %q2, %q2\n\t"
        "movq %q0, %q0\n\t"
        "movq %q1, %q1"
        : "+r"(a), "+r"(b), "+r"(c)
        :
        : "memory");
    ZASSERT(a == 11);
    ZASSERT(b == 22);
    ZASSERT(c == 33);
    zprintf("zegarmistrz-asm-ok-reordered-placeholders\n");
    return 0;
}
