#include <stdio.h>

/* The dispatch branch may sit at any virtual frame depth: the model's body
   stack is virtualized (the arm64 depth machinery keys the body's own frame
   slots per statement), and the converted call's outgoing window rides the
   real sp, so the synthetic epilogue tears the frame down correctly from any
   depth. This dispatcher pushes a local, writes it, THEN tail-branches with
   the local's content marshalled as the callee's argument — and the
   fall-through path pops the same local. */
extern long depth_disp(long v, long mode);

int main(void) {
    long r1 = depth_disp(10, 1);   /* the dispatch path, from a pushed frame */
    long r2 = depth_disp(10, 0);   /* the fall-through path returns the local */
    if (r1 != 260 || r2 != 20) {
        printf("FAIL: %ld %ld\n", r1, r2);
        return 1;
    }
    printf("tailcall depth arm ok\n");
    return 0;
}
