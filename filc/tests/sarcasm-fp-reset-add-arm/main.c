#include <stdio.h>
long rsetadd(void);
long rsetadd_imm(void);
long rsetadd_pair(void);

int main()
{
    if (rsetadd() != 118) {
        printf("FAIL rsetadd\n");
        return 1;
    }
    if (rsetadd_imm() != 119) {
        printf("FAIL rsetadd_imm\n");
        return 1;
    }
    if (rsetadd_pair() != 55) {
        printf("FAIL rsetadd_pair\n");
        return 1;
    }
    printf("fp reset add arm ok\n");
    return 0;
}