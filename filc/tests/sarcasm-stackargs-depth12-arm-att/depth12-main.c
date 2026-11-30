#include <stdio.h>

long in12b(long *a, long *b, long *c, long *d, long *e, long *f, long *g, long *h,
           long i, long j, long k, long l);

int main()
{
    long i = 1, j = 2, k = 3, l = 4;
    /* args 9..12 = 1, 2, 3, 4: the body's depth-shifted load must read argument
       12 (4), not argument 9 (1) */
    printf("%ld\n", in12b(&i, &j, &k, &l, &i, &j, &k, &l, i, j, k, l));
    return 0;
}
