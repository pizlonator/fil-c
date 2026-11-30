#include <stdio.h>

long fprst(void);

int main()
{
    /* the post-restore reload must read the pre-restore store: 118 */
    printf("%ld\n", fprst());
    return 0;
}
