/* Pins the `.arch` forwarding and the data-section `.inst` shapes. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

extern const unsigned char inst_data[4];
void f(const uint32_t *in, uint32_t *out);

int main(void) {
    /* the data-section .inst word survives verbatim (the eor z0.d encoding,
       little-endian) */
    static const unsigned char expect[4] = {0x00, 0x30, 0xa0, 0x04};
    if (memcmp(inst_data, expect, 4) != 0) {
        printf("data .inst mismatch\n");
        return 1;
    }
    /* the spelled SVE mnemonic + the .inst form compute the same thing */
    uint32_t in[8] = {100, 200, 0, 0, 100, 200, 0, 0};
    uint32_t out[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    f(in, out);
    /* both adds wrote to out[0..3]: the spelled mnemonic's sum (200,400) is
       overwritten by the .inst form's sum (300,600) */
    if (out[0] == 300 && out[1] == 600 && out[2] == 0 && out[3] == 0) {
        printf("arch forwarding + data .inst ok\n");
        return 0;
    }
    printf("f mismatch: %u %u %u %u\n", out[0], out[1], out[2], out[3]);
    return 1;
}
