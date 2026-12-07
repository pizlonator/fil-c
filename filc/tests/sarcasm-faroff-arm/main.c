#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Runtime verification that far-offset loads/stores work: the checks compute
   the true access address (base + full offset) and the accesses see the real
   data at the far offset. Each offset pins one encodability case of the
   split-check-address fix (see faroff.s). */
void load_far(void* dst, const void* src);
void load_qmax(void* dst, const void* src);
void load_dmax(void* dst, const void* src);
void load_wmax(void* dst, const void* src);
void load_4095(void* dst, const void* src);
void load_4096(void* dst, const void* src);
void load_neg8(void* dst, const void* src);
void store_far(void* base);

static void fill(unsigned char* p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        p[i] = (unsigned char)(i * 31 + 7);
}

int main()
{
    unsigned char* src = malloc(8192);
    unsigned char* dst = malloc(64);
    fill(src, 8192);

    /* The issue's exact repro shape: 16-byte vector load at [x1 + 4112]. */
    memset(dst, 0, 32);
    load_far(dst, src);
    printf("q4112: %d\n", memcmp(dst, src + 4112, 16) == 0);

    /* q-form scaled ceiling: 4095 * 16 = 65520. */
    unsigned char* big = malloc(65536);
    fill(big, 65536);
    memset(dst, 0, 32);
    load_qmax(dst, big);
    printf("q65520: %d\n", memcmp(dst, big + 65520, 16) == 0);

    /* d-form scaled ceiling: 4095 * 8 = 32760 (8-byte access). */
    unsigned char* mid = malloc(32768);
    fill(mid, 32768);
    memset(dst, 0, 32);
    load_dmax(dst, mid);
    printf("d32760: %d\n", memcmp(dst, mid + 32760, 8) == 0);

    /* w-form scaled ceiling: 4095 * 4 = 16380 (4-byte access). */
    unsigned char* wm = malloc(16384);
    fill(wm, 16384);
    memset(dst, 0, 32);
    load_wmax(dst, wm);
    printf("w16380: %d\n", memcmp(dst, wm + 16380, 4) == 0);

    /* imm12 boundary: 4095 (the byte form's scale-1 offset fills imm12
       exactly) assembles as the plain form, 4096 rides the `lsl #12` fold for
       the x form; both take the unchanged single-op path. */
    memset(dst, 0, 32);
    load_4095(dst, src);
    printf("x4095: %d\n", memcmp(dst, src + 4095, 1) == 0);
    memset(dst, 0, 32);
    load_4096(dst, src);
    printf("x4096: %d\n", memcmp(dst, src + 4096, 8) == 0);

    /* Unscaled negative offset (the assembler folds the ldr into ldur; the
       check address is base - 8). */
    memset(dst, 0, 32);
    load_neg8(dst, src + 8);
    printf("x-8: %d\n", memcmp(dst, src, 8) == 0);

    /* Far store: the stored word lands at base + 4112. */
    store_far(src);
    unsigned char want[8] = {0x34, 0x12, 0x78, 0x56, 0xab, 0x90, 0xef, 0xcd};
    printf("st4112: %d\n", memcmp(src + 4112, want, 8) == 0);
    return 0;
}
