#include <stdio.h>
long pf_heap(long *p);
long pf_heap_shift(long *p);
long pf_prfum(long *p);
long pf_frame(long *p);
long pf_stale(long *p);

int main()
{
    long v;
    v = 42;
    if (pf_heap(&v) != 77) {
        printf("FAIL pf_heap\n");
        return 1;
    }
    if (pf_heap_shift(&v) != 78) {
        printf("FAIL pf_heap_shift\n");
        return 1;
    }
    if (pf_prfum(&v) != 31) {
        printf("FAIL pf_prfum\n");
        return 1;
    }
    if (pf_frame(&v) != 55) {
        printf("FAIL pf_frame\n");
        return 1;
    }
    if (pf_stale(&v) != 66) {
        printf("FAIL pf_stale\n");
        return 1;
    }
    printf("prfm arm ok\n");
    return 0;
}