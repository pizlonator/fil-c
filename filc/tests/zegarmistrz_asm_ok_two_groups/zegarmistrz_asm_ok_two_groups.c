// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// TWO label groups in ONE asm statement, each of the full
// poison_range-shaped form (numeric label, pushsection/balign/long/
// popsection block, then three movq self-moves), with six "+r" unsigned
// long long operands. The matcher's repetition-of-groups rule accepts any
// number of movq groups as long as the placeholders across the whole
// statement are a bijection of 0..K-1, so the asm compiles to verbatim
// self-moves and natively all six values pass through unchanged.
#include <stdint.h>
#include <stdfil.h>

int main(void)
{
    unsigned long long a = 1;
    unsigned long long b = 2;
    unsigned long long c = 3;
    unsigned long long d = 4;
    unsigned long long e = 5;
    unsigned long long f = 6;
    __asm__ __volatile__(
        "0:\n\t"
        ".pushsection .zegarmistrz_two_a,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 0b - .\n\t"
        ".popsection\n\t"
        "movq %q0, %q0\n\t"
        "movq %q1, %q1\n\t"
        "movq %q2, %q2\n\t"
        "1:\n\t"
        ".pushsection .zegarmistrz_two_b,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 1b - .\n\t"
        ".popsection\n\t"
        "movq %q3, %q3\n\t"
        "movq %q4, %q4\n\t"
        "movq %q5, %q5"
        : "+r"(a), "+r"(b), "+r"(c), "+r"(d), "+r"(e), "+r"(f)
        :
        : "memory");
    ZASSERT(a == 1);
    ZASSERT(b == 2);
    ZASSERT(c == 3);
    ZASSERT(d == 4);
    ZASSERT(e == 5);
    ZASSERT(f == 6);
    zprintf("zegarmistrz-asm-ok-two-groups\n");
    return 0;
}
