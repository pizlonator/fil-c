#include <stdio.h>
#include <stdlib.h>

/* ldxp at buf+8 of a 32-byte object: 8-aligned but not 16, in bounds — so
   the 16-byte natural-alignment check is what must fire. */
void ldxppair(long* p);

int main()
{
    char* buf = malloc(32);
    printf("expect trap:\n");
    fflush(stdout);
    ldxppair((long*)(buf + 8));
    printf("SHOULD NOT PRINT\n");
    return 0;
}
