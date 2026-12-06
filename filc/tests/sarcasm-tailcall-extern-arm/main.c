#include <stdio.h>

/* The bsaes-armv8.pl shape: an UNCONDITIONAL tail branch to an EXTERN symbol
   carrying an inline signature annotation (`b ext_worker ;! long(long)`) — the
   cross-function jump to a function defined in C. The conversion marshals the
   brancher's argument webs through the annotated call and returns to the
   brancher's caller. */
long ext_worker(long x) { return x * 7 + 3; }
extern long bsaes_disp(long v);

int main(void) {
    /* v < 10 -> the `b ext_worker` tail branch: v*7+3 */
    long r1 = bsaes_disp(5);
    /* v >= 10 -> the fall-through path: v + 4096 */
    long r2 = bsaes_disp(20);
    if (r1 != 38 || r2 != 4116) {
        printf("FAIL: %ld %ld\n", r1, r2);
        return 1;
    }
    printf("tailcall extern arm ok\n");
    return 0;
}
