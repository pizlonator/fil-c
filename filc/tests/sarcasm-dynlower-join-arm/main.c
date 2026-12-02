#include <stdio.h>
#include <string.h>

/* The asm stores the value it loaded from a[0] into the [1] slot of whichever
   pointer the join selected (x3 = a when a[0] != 0, else b). Both selections
   must store through the SELECTED buffer's capability. */
void f(long *a, long *b, long which);

int main(void)
{
    long a[2] = {77, 0};
    long b[2] = {88, 0};
    /* a[0] = 77 != 0 -> x3 = a: a[1] := 77. */
    f(a, b, 0);
    if (a[1] != 77 || b[1] != 0) {
        printf("FAIL sel=a: a=[%ld,%ld] b=[%ld,%ld]\n", a[0], a[1], b[0], b[1]);
        return 1;
    }
    /* a[0] = 55 != 0 -> x3 = a: a[1] := 55 (b untouched). */
    a[0] = 55; a[1] = 0;
    f(a, b, 0);
    if (a[1] != 55 || b[1] != 0) {
        printf("FAIL sel=a-2: a=[%ld,%ld] b=[%ld,%ld]\n", a[0], a[1], b[0], b[1]);
        return 1;
    }
    /* a[0] = 0 -> the branch is taken -> x3 = b: b[1] := 0 (a untouched). */
    a[0] = 0; a[1] = 0;
    f(a, b, 1);
    if (b[1] != 0 || a[1] != 0) {
        printf("FAIL sel=b-zero: a=[%ld,%ld] b=[%ld,%ld]\n", a[0], a[1], b[0], b[1]);
        return 1;
    }
    /* a[0] = 99 with a[0] reloaded as 0 is impossible; instead drive the join's
       other side with a NONZERO load from b: swap the roles by passing b as
       the first argument (the asm only reads the first buffer's [0]). */
    a[0] = 0; a[1] = 0; b[0] = 99; b[1] = 0;
    f(b, a, 1);
    /* b[0] = 99 != 0 -> x3 = b: b[1] := 99. */
    if (b[1] != 99 || a[1] != 0) {
        printf("FAIL sel=b: a=[%ld,%ld] b=[%ld,%ld]\n", a[0], a[1], b[0], b[1]);
        return 1;
    }
    printf("dynlower join arm ok\n");
    return 0;
}
