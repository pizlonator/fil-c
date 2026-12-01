// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// The raw zegarmistrz_is_in shape: ONE label group plus the single xorl
// self-xor, one "+r" unsigned int (i32) operand, and a "cc" clobber. The
// matcher allowlists this shape, so the asm compiles to a verbatim xorl,
// and natively the xor zeroes the register (the emulator would produce 1
// instead -- that flow is covered by projects/zegarmistrz).
#include <stdint.h>
#include <stdfil.h>

int main(void)
{
    unsigned xi = 7;
    __asm__ __volatile__(
        "0:\n\t"
        ".pushsection .zegarmistrz_is_in,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 0b - .\n\t"
        ".popsection\n\t"
        "xorl %k0, %k0"
        : "+r"(xi)
        :
        : "cc");
    ZASSERT(xi == 0);
    zprintf("zegarmistrz-asm-ok-xorl\n");
    return 0;
}
