#include <stdio.h>

long sum8w(long *a, long *b, long n, long *c, long m, long *d, long *e, long *f,
           long *g, long *h);

int main()
{
    long a = 1, b = 2, c = 4, d = 8, e = 16, f = 32, g = 64, h = 128;
    /* 18 fast-CC words: args 9 and 10 (g, h) arrive as AAPCS stack arguments */
    long r = sum8w(&a, &b, 100, &c, 200, &d, &e, &f, &g, &h);
    /* 1+2+100+4+200+8+16+32+64+128 = 555 */
    printf("%ld\n", r);
    return 0;
}
