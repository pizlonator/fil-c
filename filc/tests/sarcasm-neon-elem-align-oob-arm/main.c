#include <stdio.h>
#include <stdlib.h>

/* ld1 {v0.16b} 12 bytes into a 16-byte malloc: 4 bytes short. The address
   is 4-mod-8, so the relaxed element-size alignment passes and the BOUNDS
   check fires. The runtime reports bounds failures before alignment
   failures, so this test passes unchanged with or without the alignment
   relaxation: it pins that the bounds check did not loosen, not the
   relaxation itself. */
void oob16(void* p);

int main()
{
    char* p = malloc(16);
    printf("expect trap:\n");
    fflush(stdout);
    oob16(p + 12);
    printf("SHOULD NOT PRINT\n");
    return 0;
}
