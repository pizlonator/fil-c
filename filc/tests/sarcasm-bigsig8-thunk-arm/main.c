#include <stdio.h>

long extbig8(long *a, long *b, long *c, long *d, long *e,
             long n1, long n2, long n3, long n4);
long callbig8(long *a, long *b, long *c, long *d, long *e,
              long n1, long n2, long n3, long n4);
long callbig9(long *a, long *b, long *c, long *d, long *e,
              long n1, long n2, long n3, long n4, long extra);

/* 1+2+4+8+16 + 3*2 + 5*4 + 7*8 + 11*16 = 31 + 6 + 20 + 56 + 176 = 289 */
int main()
{
    long a = 1, b = 2, c = 4, d = 8, e = 16;
    /* C -> sarcasm function: the fast CC directly, with six stack words */
    long r1 = extbig8(&a, &b, &c, &d, &e, 3, 5, 7, 11);
    /* asm -> asm: the exe's own resolver thunk, FAST path (in-place stack words) */
    long r2 = callbig8(&a, &b, &c, &d, &e, 3, 5, 7, 11);
    /* asm -> asm: the exe's own resolver thunk, GENERIC path (buffer CC, stack
       words read back above the thunk frame) into the sarcasm callee's 2ET */
    long r3 = callbig9(&a, &b, &c, &d, &e, 3, 5, 7, 11, 0);
    printf("%ld %ld %ld\n", r1, r2, r3);
    return 0;
}
