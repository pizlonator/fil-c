#include <stdio.h>
long pop_full(long *p);
long pop_pair_then_single(long *p);
long pop_no_lr_pop(long *p);
long pop_early_exit(long *p);

int main()
{
    long v = 9;
    if (pop_full(&v) != 88) {
        printf("FAIL pop_full\n");
        return 1;
    }
    if (pop_pair_then_single(&v) != 120) {
        printf("FAIL pop_pair_then_single\n");
        return 1;
    }
    if (pop_no_lr_pop(&v) != 7) {
        printf("FAIL pop_no_lr_pop\n");
        return 1;
    }
    if (pop_early_exit(0) != 41) {
        printf("FAIL pop_early_exit(0)\n");
        return 1;
    }
    if (pop_early_exit(&v) != 42) {
        printf("FAIL pop_early_exit(1)\n");
        return 1;
    }
    printf("fp pop arm ok\n");
    return 0;
}