#include <stdio.h>

long driver(long *a, long *b, long *c, long *d, long *e, int n);
long driver9(long *a, long *b, long *c, long *d, long *e, long *f, long *g, long *h, long m);
long driver13(long *a);

/* the C side asserts every received argument */
__attribute__((noinline)) long cfn5(long *a, long *b, long n) {
    if (*a != 1 || *b != 2 || n != 1000)
        printf("cfn5 BAD ARGS: %ld %ld %ld\n", *a, *b, n);
    return *a + *b + n;
}
__attribute__((noinline)) long cfn11(long *a, long *b, long *c, long *d, long *e, int n) {
    if (*a != 1 || *b != 2 || *c != 4 || *d != 8 || *e != 16 || n != 1000)
        printf("cfn11 BAD ARGS\n");
    return *a + *b + *c + *d + *e + n;
}
__attribute__((noinline)) long cfnstr(long *a, long *b, long n, long *c) {
    if (*a != 1 || *b != 2)
        printf("cfnstr BAD ARGS\n");
    /* the fourth argument marshals through the callsite-straddling window word:
       a null lower when the caller passed NULL, a rooted lower otherwise */
    return *a + *b + n + (c ? *c : 0);
}
__attribute__((noinline)) long cfn12(long *a, long *b, long *c, long *d, long *e,
                                     long *f, long *g, long *h,
                                     long n1, long n2, long n3, long n4, long n5, long n6) {
    /* every pointer argument must arrive intact (eight DISTINCT computed
       values, arr[i] = &arr[i-1] pointing at powers of two) */
    if (*a != 2 || *b != 4 || *c != 8 || *d != 16
        || *e != 32 || *f != 64 || *g != 128 || *h != 256)
        printf("cfn12 BAD PTRS\n");
    return 8 + 2 * (n1 + n2 + n3 + n4 + n5 + n6);
}
__attribute__((noinline)) long cfn9(long *a, long *b, long *c, long *d, long *e,
                                    long *f, long *g, long *h, long m) {
    if (*a != 1 || *b != 2 || *c != 4 || *d != 8 || *e != 16 || *f != 32
        || *g != 64 || *h != 128 || m != 2000)
        printf("cfn9 BAD ARGS\n");
    return *a + *b + *c + *d + *e + *f + *g + *h + m;
}

/* mismatch: really long(ptr) — the callsite declares the 14-word signature, so
   the resolver takes the generic buffer-CC path and cread receives arg0 only */
long callcread(long *p);
__attribute__((noinline)) long cread(long *p) {
    return *p + 7;
}

int main()
{
    long a = 1, b = 2, c = 4, d = 8, e = 16, f = 32, g = 64, h = 128;
    long arr[9] = {0, 2, 4, 8, 16, 32, 64, 128, 256};
    /* 1+2+4+8+16+32+64+128+2000 = 2255 (the incoming stack arg m rides the
       forwarded outgoing window word) */
    printf("%ld\n", driver9(&a, &b, &c, &d, &e, &f, &g, &h, 2000));
    /* 35 + 7 = 42 (generic buffer-CC path of the 14-word callsite signature) */
    long v = 35;
    printf("%ld\n", callcread(&v));
    /* driver = (1+2+1000) + (1+2+4+8+16+1000) + (1+2+3) + (1+2+4+8)
       = 1003 + 1031 + 6 + 15 = 2055 (the two cfnstr calls add the
       callsite-straddling pointer, null-capability and root-slot-reload
       lower cases) */
    printf("%ld\n", driver(&a, &b, &c, &d, &e, 1000));
    /* driver13 = 8 + 2*(1+2+3+4+5+6) + (1+2+3+4+5+6) = 8 + 42 + 21 = 71
       (spill reloads inside the outgoing window must re-base correctly) */
    printf("%ld\n", driver13(&arr[0]));
    return 0;
}
