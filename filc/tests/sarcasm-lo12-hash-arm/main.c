/* The `#:lo12:` spelling (the `#` immediate introducer before the reloc
   decoration): the adrp+add #:lo12: pair over a readonly local table seeds a
   capability-bounded pointer, so every access through it is bounds-checked
   exactly like compiled Fil-C. The expected values mirror the .s tables byte
   for byte. */
#include <stdio.h>
long load_first(void);
long load_second(void);
long load_imm(void);
long load_arith(void);
long load_diff_dest(void);
long load_t2(void);
long load_t2_mid(void);
long load_t2_sum(void);
long load_t3(void);
long load_t3_2(void);

int main()
{
    if (load_first() != (long)0x0123456789abcdefL) {
        printf("FAIL load_first\n");
        return 1;
    }
    if (load_second() != (long)0xfedcba9876543210L) {
        printf("FAIL load_second\n");
        return 1;
    }
    if (load_imm() != (long)0xfedcba9876543210L) {
        printf("FAIL load_imm\n");
        return 1;
    }
    if (load_arith() != (long)0xfedcba9876543210L) {
        printf("FAIL load_arith\n");
        return 1;
    }
    if (load_diff_dest() != (long)0x0123456789abcdefL) {
        printf("FAIL load_diff_dest\n");
        return 1;
    }
    if (load_t2() != 200) {
        printf("FAIL load_t2\n");
        return 1;
    }
    if (load_t2_mid() != 500) {
        printf("FAIL load_t2_mid\n");
        return 1;
    }
    if (load_t2_sum() != 2100) {
        printf("FAIL load_t2_sum\n");
        return 1;
    }
    if (load_t3() != 77) {
        printf("FAIL load_t3\n");
        return 1;
    }
    if (load_t3_2() != 88) {
        printf("FAIL load_t3_2\n");
        return 1;
    }
    printf("lo12 hash arm ok\n");
    return 0;
}