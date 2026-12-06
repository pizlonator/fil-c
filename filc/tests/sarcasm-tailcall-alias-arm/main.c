#include <stdio.h>

/* The sha512-armv8.pl / ghashv8-armx.pl dispatcher shapes: the dispatch
   branches name ENTRY-ADJACENT ALIASES of the variant bodies — a label
   immediately AFTER the variant's annotated entry label (sha512's
   `.Lv8_entry:`, ghashv8's `.Lgcm_ghash_v8_4x:`) and a label immediately
   BEFORE it. Branching to the alias must enter the variant exactly at its
   entry. */
extern long alias_disp(long mode, long v);

int main(void) {
    /* mode 1 -> b.ne post_alias (the .Lv8_entry shape) */
    long r1 = alias_disp(1, 10);
    /* mode 2 -> b.hs pre_alias (a label preceding the entry) */
    long r2 = alias_disp(2, 10);
    /* mode 3 -> b.lo post_alias_2 (the second post-alias of the same body) */
    long r3 = alias_disp(3, 10);
    /* mode 0 -> the scalar fall-through */
    long r4 = alias_disp(0, 10);
    if (r1 != 51 || r2 != 63 || r3 != 84 || r4 != 10) {
        printf("FAIL: %ld %ld %ld %ld\n", r1, r2, r3, r4);
        return 1;
    }
    printf("tailcall alias arm ok\n");
    return 0;
}
