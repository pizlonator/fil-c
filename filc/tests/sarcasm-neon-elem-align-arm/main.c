#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Issue #390: vector (NEON) accesses must check the ELEMENT-size alignment
   (or none for the whole-register/single-structure forms), not a flat 8
   bytes. Every shape here touches memory through a not-8-aligned address:
   byte loads at odd offsets, 4s/2s loads at +4, 8h loads at +2, stq_misdst's
   store at +3, and the wolfSSL SHA-1 shape whose input buffer sits at
   offset 20 (4 mod 8) of the hash state. The old rule demanded 8-byte
   alignment exactly when an access was 16+ bytes (total, across registers)
   and left everything smaller at align 1, so before the fix the 16+-byte
   shapes (copy16b, copyq, copy2x16b, copypairq, copy4s, copy8h, ld2_8b —
   two 8-byte registers = 16, stq_misdst, ldq_writeback) each printed
   "filc safety error: alignment requirement of 8 bytes not met.", while
   the <=8-byte shapes (copy8b, copy2s — 8-byte arrangements; ld1r4s,
   lane2s — single 4-byte elements) were already checked at align 1 and
   passed; now they all run and move the right bytes. */

void copy16b(void* dst, const void* src);
void copyq(void* dst, const void* src);
void copy2x16b(void* dst, const void* src);
void copypairq(void* dst, const void* src);
void copy4s(void* dst, const void* src);
void copy8h(void* dst, const void* src);
void copy8b(void* dst, const void* src);
void copy2s(void* dst, const void* src);
void ld1r4s(void* dst, const void* src);
void lane2s(void* dst, const void* src);
void ld2_8b(void* dst, const void* src);
void stq_misdst(void* dst, const void* src);
void ldq_writeback(void* dst, const void* src);

/* The issue's exact repro source: an ordinary 4-byte-aligned static array. */
static unsigned int in[16] = {1,2,3,4,5};

/* The wolfSSL SHA-1 shape: the input buffer sits at offset 20 of the hash
   state (4 mod 8 — not 8-aligned). */
struct ws_sha1 {
    unsigned int h[5];        /* offsets 0..19 */
    unsigned char buffer[64]; /* offset 20 — the SHA-1 input buffer */
    unsigned char more[16];
};
static struct ws_sha1 ws;

/* A 16-aligned scratch base; accesses below use +1/+2/+4 offsets. */
static char big[64] __attribute__((aligned(16)));
static char out[64] __attribute__((aligned(16)));
static char ref[64];

int main()
{
    for (int i = 0; i < 64; i++) big[i] = (char)(i * 3 + 7);
    memset(out, 0, sizeof(out));

    /* The issue's exact repro: ld1 {v0.16b} from a 4-byte-aligned pointer
       must print ok 2 (in[1] == 2). */
    memset(out, 0, 16);
    copy16b(out, in + 1);
    printf("ok %d\n", ((unsigned char*)out)[0]);

    memset(ref, 0, sizeof(ref));
    memset(out, 0, sizeof(out));
    memcpy(ref, big + 1, 16);
    copy16b(out, big + 1);
    printf("copy16b: %d\n", memcmp(out, ref, 16) == 0);

    memset(out, 0, 16);
    copyq(out, big + 4);
    printf("copyq+4: %d\n", memcmp(out, big + 4, 16) == 0);

    /* The wolfSSL SHA-1 shape: ldr q0 from (base + 20). */
    memset(out, 0, 16);
    copyq(out, ws.buffer);
    printf("sha1off20: %d\n", memcmp(out, ws.buffer, 16) == 0);

    memset(ref, 0, sizeof(ref));
    memset(out, 0, sizeof(out));
    memcpy(ref, big + 1, 32);
    copy2x16b(out, big + 1);
    printf("copy2x16b: %d\n", memcmp(out, ref, 32) == 0);

    memset(out, 0, 32);
    copypairq(out, big + 1);
    printf("copypairq: %d\n", memcmp(out, big + 1, 32) == 0);

    memset(out, 0, 16);
    copy4s(out, big + 4);
    printf("copy4s: %d\n", memcmp(out, big + 4, 16) == 0);

    memset(out, 0, 16);
    copy8h(out, big + 2);
    printf("copy8h: %d\n", memcmp(out, big + 2, 16) == 0);

    memset(out, 0, 8);
    copy8b(out, big + 1);
    printf("copy8b: %d\n", memcmp(out, big + 1, 8) == 0);

    memset(out, 0, 8);
    copy2s(out, big + 4);
    printf("copy2s: %d\n", memcmp(out, big + 4, 8) == 0);

    /* ld1r {v0.4s}: one 4-byte element, splatted — byte-aligned source ok. */
    memset(out, 0, 16);
    ld1r4s(out, big + 1);
    {
        /* ld1r {v0.4s} replicates the ONE 4-byte element at big+1 across the
           whole register: every 4-byte lane must equal big[1..4]. */
        int ok = 1;
        for (int i = 0; i < 4; i++)
            if (memcmp(out + i * 4, big + 1, 4) != 0) ok = 0;
        printf("ld1r4s: %d\n", ok);
    }

    /* ld1 {v0.s}[1]: one 4-byte element into lane 1 (lane 0 was zeroed). */
    memset(out, 0, 16);
    lane2s(out, big + 1);
    printf("lane2s: %d %d\n",
           ((unsigned int*)out)[0] == 0,
           memcmp(out + 4, big + 1, 4) == 0);

    /* ld2/st2 .8b: de-interleave then re-interleave = identity round trip. */
    memset(out, 0, 16);
    ld2_8b(out, big + 1);
    printf("ld2_8b: %d\n", memcmp(out, big + 1, 16) == 0);

    /* A q-reg STORE to a not-8-aligned destination. */
    memset(out, 0, 64);
    stq_misdst(out + 3, big + 1);
    printf("stq_misdst: %d\n", memcmp(out + 3, big + 1, 16) == 0);

    /* Writeback form of a q load: [x1], #16. */
    memset(out, 0, 16);
    ldq_writeback(out, big + 1);
    printf("ldq_writeback: %d\n", memcmp(out, big + 1, 16) == 0);

    return 0;
}
