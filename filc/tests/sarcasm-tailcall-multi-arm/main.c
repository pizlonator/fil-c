#include <stdio.h>

/* The armv8-mont.pl dispatcher shape: one signature-annotated dispatcher with
   MULTIPLE cross-function dispatch branches (cbnz / tbz / b / cbz — the
   bn_mul_mont family) to three different same-file signatured functions. The
   signature is the armv8-mont one (5 pointers + 1 size_t = 11 dense fast-CC
   words; words beyond the sixth marshal through the outgoing stack-argument
   window sourced from the dispatcher's own incoming argument webs). Every
   dispatch path must return the variant's value to the dispatcher's caller. */
struct m { long v; };

extern long mont_disp(void *rp, void *ap, void *np, void *n0, void *bp, unsigned long num);

int main(void) {
    struct m a, b, n, n0, z;
    a.v = 3; b.v = 5; n.v = 11; n0.v = 100; z.v = 1000;
    /* num==0 -> the cbz fall-through into the scalar body: a+b+n+n0+bp+num */
    long r1 = mont_disp(&a, &b, &n, &n0, &z, 0);
    /* num>=7 -> the b.hs branch into mont_neon8: (a+b)*b + n + num */
    long r2 = mont_disp(&a, &b, &n, &n0, &z, 7);
    /* num even -> the tst+b.eq branch into mont_sqr8 (its entry-adjacent
       alias): a*a*2 + n + num */
    long r3 = mont_disp(&a, &b, &n, &n0, &z, 4);
    /* num odd and small -> the b branch into mont_odd: n*8 + num + 3 */
    long r4 = mont_disp(&a, &b, &n, &n0, &z, 5);
    if (r1 != 1119 || r2 != 58 || r3 != 33 || r4 != 96) {
        printf("FAIL: %ld %ld %ld %ld\n", r1, r2, r3, r4);
        return 1;
    }
    printf("tailcall multi arm ok\n");
    return 0;
}
