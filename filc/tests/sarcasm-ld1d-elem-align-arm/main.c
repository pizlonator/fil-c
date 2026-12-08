#include <stdio.h>
#include <stdlib.h>

/* ld1 {v0.1d} at base+4: in bounds, but 4 mod 8. The 8-byte element
   alignment must fire, exactly like the compiler's rule for the same
   access. The old rule left this 8-byte access at align 1, so this trap
   is the runtime pin of the issue-390 change's only intentional
   tightening (pre-fix this program ran to completion and exited 0). */
void ld1d(void* p);

int main()
{
    static char buf[32] __attribute__((aligned(16)));
    printf("expect trap:\n");
    fflush(stdout);
    ld1d(buf + 4);
    printf("SHOULD NOT PRINT\n");
    return 0;
}
