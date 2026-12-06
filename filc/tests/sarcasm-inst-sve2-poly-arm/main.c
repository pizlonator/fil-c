/* Runtime KATs for the SVE2 Poly1305-shaped `.inst` words (see sve2poly.s). */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

void sve2_poly_mul(const uint32_t *in, uint64_t *out);
void sve2_poly_mask(const uint32_t *in, uint32_t *out);

int main(void) {
    int ok = 1;

    /* the multiply-and-accumulate + the narrowing */
    {
        uint32_t in[8] = {3, 5, 7, 9, 11, 13, 15, 17};
        uint64_t out[12];
        memset(out, 0, sizeof(out));
        sve2_poly_mul(in, out);
        /* umlalb z20.d, z15.s, z0.s[2]: .d[j] += in[2j] * in[2] (the "B"
           = the bottom .s of each .d pair; the [2] = the .s element index) */
        uint64_t ref0[2], ref1[2];
        for (int j = 0; j < 2; j++) {
            ref0[j] = (uint64_t)in[2 * j] * in[2];
            ref1[j] = (uint64_t)in[2 * j] * in[2];
        }
        if (out[0] == ref0[0] && out[1] == ref0[1] &&
            out[2] == ref1[0] && out[3] == ref1[1]) {
        } else {
            printf("sve2 poly mul mismatch: %llu/%llu want %llu/%llu; "
                   "%llu/%llu want %llu/%llu\n",
                   (unsigned long long)out[0], (unsigned long long)out[1],
                   (unsigned long long)ref0[0], (unsigned long long)ref0[1],
                   (unsigned long long)out[4], (unsigned long long)out[5],
                   (unsigned long long)ref1[0], (unsigned long long)ref1[1]);
            ok = 0;
        }
        /* shrnb z30.s, z21.d, #26 over z21 = ref1's .d view */
        uint32_t nref[4];
        for (int j = 0; j < 4; j++)
            nref[j] = (uint32_t)(ref1[j / 2] >> (26 + 32 * (j % 2)));
        uint32_t sres[4];
        memcpy(sres, (const uint32_t *)&out[4], 16);
        if (memcmp(sres, nref, 16) == 0) {
        } else {
            printf("sve2 poly shrnb mismatch: %u %u %u %u\n",
                   sres[0], sres[1], sres[2], sres[3]);
            ok = 0;
        }
    }

    /* the zero-mask: and with the zeroed z31 -> 0 */
    {
        uint32_t in[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        uint32_t out[8];
        memset(out, 0, sizeof(out));
        sve2_poly_mask(in, out);
        if (out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0) {
        } else {
            printf("sve2 poly mask mismatch: %u %u %u %u\n",
                   out[0], out[1], out[2], out[3]);
            ok = 0;
        }
    }

    if (ok) {
        printf("inst sve2 poly ok\n");
        return 0;
    }
    return 1;
}
