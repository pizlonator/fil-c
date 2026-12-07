#include <stdio.h>
#include <stdlib.h>

/* A 16-byte NEON load starting at base+4112 against a 4112-byte object: the
   access begins exactly at the upper bound, so the far-offset check must
   trap. */
void load_far_oob(void* dst, const void* src);

int main()
{
    void* p = malloc(4112);
    void* d = malloc(16);
    printf("expect trap:\n");
    fflush(stdout);
    load_far_oob(d, p);
    printf("SHOULD NOT PRINT\n");
    return 0;
}
