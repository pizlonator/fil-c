#include <stdio.h>

void add4(long *dst, const long *a, const long *b, long c);

int main()
{
    /* 7 fast-CC words: the long rides the (marshalled) incoming stack word */
    long a = 100, b = 23;
    long d = 0;
    add4(&d, &a, &b, 1000);                 /* 100+23+1000 = 1123 */
    if (d != 1123) { printf("add4 FAIL1 %ld\n", d); return 1; }
    long e = 40, f = 2;
    add4(&d, &e, &f, 0);                    /* 40+2+0 = 42 */
    if (d != 42) { printf("add4 FAIL2 %ld\n", d); return 1; }
    add4(&d, &d, &e, -1);                   /* 42+40-1 = 81 */
    if (d != 81) { printf("add4 FAIL3 %ld\n", d); return 1; }
    printf("add4 ok\n");
    return 0;
}
