#include <stdio.h>

/* The x30/return-address integrity property of the cross-function-jump model.
   A literal hardware tail branch does not touch x30, so the callee's authored
   `stp x29,x30,[sp,#-N]!` would save whatever x30 held at the branch point and
   its epilogue would return THERE — a dispatch shape that clobbers x30 before
   the branch (a `bl` helper call) could never return soundly on the literal
   reading. The sarcasm model converts the branch into an annotated call plus a
   synthetic epilogue: the bl writes its own return address, the callee returns
   to the call site, and the synthetic epilogue's ret reads x30 as restored by
   the function's own synthesized frame (the entry x30 was saved into the frame
   slot). The branch-point x30 state is therefore irrelevant — this test
   clobbers it on the dispatch path and asserts the dispatcher still returns to
   its caller, from a call depth of two. */
extern long x30_disp(long v, long mode);

int main(void) {
    /* mode 1 -> the dispatch path, with a bl clobbering x30 right before the
       branch; the tail-called body must return to US (x30_disp's caller). */
    long r1 = x30_disp(21, 1);
    /* mode 0 -> the plain path (no dispatch) */
    long r2 = x30_disp(21, 0);
    if (r1 != 133 || r2 != 42) {
        printf("FAIL: %ld %ld\n", r1, r2);
        return 1;
    }
    printf("tailcall x30 arm ok\n");
    return 0;
}
