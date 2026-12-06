#include <stdio.h>

/* The >8-argument tail call: the arm64 yolo (AAPCS) view puts the 9th and
   later integer-class arguments in the INCOMING STACK-ARGUMENT band, modeled
   as virtual slot webs seeded from the incoming fast-CC dense stack words. A
   tail branch whose signature needs stack words must marshal them from those
   incoming slots (a hardware tail branch passes them through in place). This
   dispatcher (8 pointers + 1 long: the long is the 9th integer-class argument,
   a yolo stack argument) tail-branches a same-file variant with the same
   signature on one path and sums the arguments itself on the other. */
struct m { long v; };
extern long stack_disp(void *p1, void *p2, void *p3, void *p4, void *p5,
                       void *p6, void *p7, void *p8, long extra);

int main(void) {
    struct m a, b, c, d, e, f, g, h;
    a.v = 1; b.v = 2; c.v = 3; d.v = 4; e.v = 5; f.v = 6; g.v = 7; h.v = 8;
    /* extra == 0 -> the fall-through body sums the pointers' targets */
    long r1 = stack_disp(&a, &b, &c, &d, &e, &f, &g, &h, 0);
    /* extra != 0 -> the tail branch into the variant (same computation, so
       the marshalled stack word must arrive intact) */
    long r2 = stack_disp(&a, &b, &c, &d, &e, &f, &g, &h, 9);
    if (r1 != 36 || r2 != 45) {
        printf("FAIL: %ld %ld\n", r1, r2);
        return 1;
    }
    printf("tailcall stackargs arm ok\n");
    return 0;
}
