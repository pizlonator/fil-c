#include <stdio.h>

long h9(long *a, long *b, long *c, long *d, long *e, long *f, long *g, long *h,
        long m);

int main()
{
    long x = 7;
    /* argument 9 = 77, read before the prologue */
    printf("%ld\n", h9(&x, &x, &x, &x, &x, &x, &x, &x, 77));
    return 0;
}
