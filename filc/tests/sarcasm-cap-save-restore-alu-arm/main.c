#include <stdio.h>
#include <stdlib.h>

long cap_save_alu(unsigned long *slot, unsigned long k);

int main(void)
{
    /* A self-pointer slot: the loaded value is an address inside the slot's
       own object, so both the save-point load and the restored-capability
       load are in-bounds. If the save (on the ALU op) or the restore did not
       carry the capability, the dereference traps and the test fails. */
    unsigned long *slot = malloc(16);
    if (!slot)
        return 1;
    *slot = (unsigned long)slot;
    long v = cap_save_alu(slot, 0);
    if (v != (long)slot) {
        printf("FAIL %lx vs %p\n", v, (void *)slot);
        return 1;
    }
    printf("cap save restore alu arm ok\n");
    return 0;
}
