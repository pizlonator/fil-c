#include <stdio.h>

/* cfn9 returns its 9th / stack argument. The two calls from the asm function p2
   must observe 99 (the outgoing-area store at the deepest sp) and then 42 (the
   entry-depth store into p2's own incoming stack-argument slot) — in that
   order. */
__attribute__((noinline)) long cfn9(long *a, long *b, long *c, long *d, long *e,
                                    long *f, long *g, long *h, long m) {
    printf("%ld\n", m);
    return m;
}

long p2(long *a, long *b, long *c, long *d, long *e, long *f, long *g, long *h,
        long m);

int main()
{
    long x = 7;
    /* 99 + 42 = 141 (before the fix both calls forwarded 99: 198) */
    printf("%ld\n", p2(&x, &x, &x, &x, &x, &x, &x, &x, 5));
    return 0;
}
