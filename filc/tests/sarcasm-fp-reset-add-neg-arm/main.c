#include <stdio.h>
long rsetadd_neg(void);
long rsetadd_neg_rev(void);

int main()
{
    if (rsetadd_neg() != 42) {
        printf("FAIL rsetadd_neg\n");
        return 1;
    }
    if (rsetadd_neg_rev() != 55) {
        printf("FAIL rsetadd_neg_rev\n");
        return 1;
    }
    printf("fp reset add neg arm ok\n");
    return 0;
}
