/* Runtime KATs for sarcasm's decoded SVE `.inst` words (see sve.s). */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

void sve_chacha_qr(uint32_t *io);
unsigned sve_probes(void);
void sve_ldst(uint32_t *dst, const uint32_t *src);
void sve_permute(const uint32_t *in, uint32_t *out);
void sve_umlalb(const uint32_t *in, uint64_t *out);
void sve_uaddv_cpy_shrnb(const uint32_t *in, uint32_t *out);

static uint32_t rol(uint32_t x, unsigned n) {
    return (x << n) | (x >> (32 - n));
}

int main(void) {
    int ok = 1;

    /* the ChaCha20 quarter round: a=v0, b=v1, c=v2, d=v3 */
    {
        uint32_t io[16], ref[16];
        for (int i = 0; i < 16; i++) io[i] = 0x01020304u + 0x1010101u * i;
        for (int lane = 0; lane < 4; lane++) {
            uint32_t a = io[lane], b = io[4 + lane], c = io[8 + lane], d = io[12 + lane];
            a += b; d = rol(d ^ a, 16);
            c += d; b = rol(b ^ c, 12);
            a += b; d = rol(d ^ a, 8);
            c += d; b = rol(b ^ c, 7);
            ref[lane] = a;
            ref[4 + lane] = b;
            ref[8 + lane] = c;
            ref[12 + lane] = d;
        }
        sve_chacha_qr(io);
        if (memcmp(io, ref, sizeof(io)) == 0) {
        } else {
            printf("sve qr mismatch\n");
            ok = 0;
        }
    }

    /* the probes */
    if (sve_probes() == 1) {
    } else {
        printf("sve probes inconsistent\n");
        ok = 0;
    }

    /* the ld1w/st1w copy: two vectors (2*VL bytes) */
    {
        uint32_t src[64], dst[64];
        for (int i = 0; i < 64; i++) { src[i] = 0x13579bdfu + i; dst[i] = 0; }
        sve_ldst(dst, src);
        /* 2*VL bytes = 2*(VL/4) words; VL=128 bits here means 8 words, and the
           check is written VL-agnostically via the copied prefix: the words
           copied = 2*VL/4. We check the first 4 (the smallest legal SVE). */
        if (memcmp(dst, src, 4 * 4) == 0) {
        } else {
            printf("sve ldst mismatch: %08x %08x\n", dst[0], dst[1]);
            ok = 0;
        }
    }

    /* the permutes: zip1/zip2 of v0={1,2,3,4} and v1={5,6,7,8} */
    {
        uint32_t in[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        uint32_t out[12];
        memset(out, 0, sizeof(out));
        sve_permute(in, out);
        if (out[0] == 1 && out[1] == 5 && out[2] == 2 && out[3] == 6 &&
            out[4] == 3 && out[5] == 7 && out[6] == 4 && out[7] == 8) {
        } else {
            printf("sve permute mismatch: %u %u %u %u | %u %u %u %u\n",
                   out[0], out[1], out[2], out[3], out[4], out[5], out[6], out[7]);
            ok = 0;
        }
    }

    /* the widening multiply-accumulate: .d[j] += in[2j] * in[2] */
    {
        uint32_t in[8] = {3, 5, 7, 9, 11, 13, 15, 17};
        uint64_t out[4];
        memset(out, 0, sizeof(out));
        sve_umlalb(in, out);
        uint64_t ref[4];
        for (int j = 0; j < 4; j++) ref[j] = (uint64_t)in[2 * j] * in[2];
        if (out[0] == ref[0] && out[1] == ref[1]) {
        } else {
            printf("sve umlalb mismatch: %llu/%llu vs %llu/%llu\n",
                   (unsigned long long)out[0], (unsigned long long)out[1],
                   (unsigned long long)ref[0], (unsigned long long)ref[1]);
            ok = 0;
        }
    }

    /* the reduction/narrow: uaddv's .d sum low word = in[0]+in[2]; the shrnb
       .s[j] = (dv[j/2] >> 26) >> 32*(j%2) where dv[j] = in[4+2j] | in[5+2j]<<32 */
    {
        uint32_t in[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        uint32_t out[8];
        memset(out, 0, sizeof(out));
        sve_uaddv_cpy_shrnb(in, out);
        uint64_t dv[2];
        for (int j = 0; j < 2; j++)
            dv[j] = (uint64_t)in[4 + 2 * j] | ((uint64_t)in[5 + 2 * j] << 32);
        uint32_t nref[4];
        for (int j = 0; j < 4; j++)
            nref[j] = (uint32_t)(dv[j / 2] >> (26 + 32 * (j % 2)));
        if (out[0] == 4 && memcmp(&out[2], nref, 16) == 0) {
        } else {
            printf("sve uaddv/shrnb mismatch: uaddv=%u (want 4), shrnb=%u %u %u %u\n",
                   out[0], out[2], out[3], out[4], out[5]);
            ok = 0;
        }
    }

    if (ok) {
        printf("inst sve ok\n");
        return 0;
    }
    return 1;
}
