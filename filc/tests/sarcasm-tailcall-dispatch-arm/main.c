#include <stdio.h>

/* The vpaes-armv8.pl dispatcher shape: a signature-annotated dispatcher
   conditional-branches (b.eq/b.ne) to another same-file signatured function
   with both paths live, and the tail-called body consumes the dispatcher's
   untouched argument webs. The dispatcher must return to ITS caller on both
   paths. */
extern long disp_sel(long mode, void *buf);
extern void disp_sink(void *buf, long mode);

int main(void) {
    long buf[4];
    buf[0] = 7;
    /* mode 1 -> the b.eq tail branch into variant_body (reads *buf, x1) */
    long r1 = disp_sel(1, buf);
    /* mode 0 -> the fall-through path */
    long r2 = disp_sel(0, buf);
    /* the void tail branch: disp_sink dispatches on mode into sink_body */
    disp_sink(buf, 3);
    if (r1 != 107 || r2 != 5 || buf[0] != 3) {
        printf("FAIL: r1=%ld r2=%ld buf0=%ld\n", r1, r2, buf[0]);
        return 1;
    }
    printf("tailcall dispatch arm ok\n");
    return 0;
}
