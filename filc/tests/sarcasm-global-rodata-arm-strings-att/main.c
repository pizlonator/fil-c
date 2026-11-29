/* An .asciz string in a same-file .rodata block is a Fil-C data object on
   arm64: reading it byte-by-byte through the seeded pair is bounds-checked
   ('f'+105+'l'+99 = 414, the trailing NUL included in the object). */
#include <stdio.h>
long strsum(void);
int main()
{
    if (strsum() != 414) {
        printf("FAIL strsum\n");
        return 1;
    }
    printf("strings arm att ok\n");
    return 0;
}
