#include <stdio.h>
extern long foo(long x);
int main(void)
{
    /* lsub is x9 = x9 + 1 with the caller's value in x9 (a custom register
       convention). foo: x9 = a; call -> a+1; x10 = 2*(a+1); call -> 2*(a+1)+1;
       result = 2*(a+1) + 2*(a+1) + 1. The second call's continuation exercises
       the multi-continuation ret dispatch. */
    if (foo(7) != 33) {
        printf("FAIL: foo(7) = %ld, want 33\n", foo(7));
        return 1;
    }
    if (foo(0) != 5) {
        printf("FAIL: foo(0) = %ld, want 5\n", foo(0));
        return 1;
    }
    printf("localcall basic arm ok\n");
    return 0;
}
