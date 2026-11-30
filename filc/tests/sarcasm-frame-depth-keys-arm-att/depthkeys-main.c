#include <stdio.h>

long nf(long a);
long nf2(long *a, long m);

int main()
{
    /* 222 (deepest-sp reload) + 111 (released-sp reload) = 333 */
    printf("%ld\n", nf(0));
    /* the mid-body call forwards the mid-depth store: 99 */
    printf("%ld\n", nf2(0, 1));
    return 0;
}
