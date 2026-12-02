#include <stdio.h>
extern long callfn(long x);
extern long encfn(long x);
int main(void)
{
    /* encfn returns 77 (its own frame slot). callfn: slot=1000; first call ->
       77; [sp,#16] saves the raw 77; second call -> 77; result = 77 + 1000 +
       77 = 1154. The DISCRIMINATING assertion is the slot re-reads: encfn's
       cloned frame slot (its own [sp,#8] at the clone's execution depth) must
       never alias callfn's own [sp,#8] slot, or the 1000 would come back as 77
       (giving 231). encfn's standalone compile must agree too. */
    if (encfn(0) != 77) {
        printf("FAIL: encfn = %ld, want 77\n", encfn(0));
        return 1;
    }
    if (callfn(0) != 1154) {
        printf("FAIL: callfn = %ld, want 1154\n", callfn(0));
        return 1;
    }
    printf("localcall alias arm ok\n");
    return 0;
}
