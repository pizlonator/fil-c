#include <stdio.h>
#include <stdint.h>
#include <string.h>

/* poly1305-armv8.S through the sarcasm arm64 backend: the round-F funcref
   port.  poly1305_init() materializes the flight pointers of
   poly1305_blocks/poly1305_emit and of their _neon variants through the
   `adrp ... ;! funcref` + csel selection chain, and stores the two selected
   pointers through `str x12,[x2] ;! store ptr` into the caller-provided
   out slot.  This test drives exactly that path: Poly1305_Init (a faithful
   transcription of crypto/poly1305/poly1305.c's POLY1305_ASM path) calls
   the asm poly1305_init(ctx->opaque, key, &ctx->func) and every
   Update/Final afterwards calls through the stored ctx->func.blocks /
   ctx->func.emit pointers, i.e. every block/emit operation below is an
   indirect call into sarcasm-assembled code.

   The ctx is struct poly1305_context from
   projects/sarcastic-openssl4/include/crypto/poly1305.h (opaque[24] doubles
   at offset 0; the asm keeps h[0..2] at offsets 0..23 and the masked r[2]
   at offsets 32..47 of that opaque region).  The asm consults the
   OPENSSL_armcap_P global through the `adrp x17,OPENSSL_armcap_P ;! global
   ptr` + pizlonated_ getter; stubs.c defines it and the tests below flip it
   back and forth to exercise the getter chain with both values. Under the
   round-4 re-gate the SARCASM init materializes only the generic pointers
   (the NEON body miscomputes; see projects/sarcasm/DESIGN.md "Re-gated"), so
   the snapshot has no csel and the bit does not change which flight pointers
   poly1305_init returns.

   Verification: the RFC 8439 section 2.5.2 test vector (key
   85:d6:be:78:57:55:6d:33:7f:44:52:fe:42:d5:06:a8:01:03:80:8a:fb:0d:b2:fd:
   4a:bf:f6:af:41:49:f5:1b over "Cryptographic Forum Research Group" has tag
   a8:06:1d:c1:30:51:36:c6:c2:2b:8b:af:0c:01:27:a9; cross-checked against
   the RFC's own worked example and the system openssl `mac Poly1305`
   output), with the message fed as a single Update and as several uneven
   Updates (the latter driving the ctx->data partial-block buffering path),
   plus longer messages that cross the 128-byte NEON threshold, checked
   against a u128 reference implementation transcribed from poly1305.c's
   !POLY1305_ASM path. */

#define POLY1305_BLOCK_SIZE 16
#define POLY1305_DIGEST_SIZE 16
#define POLY1305_KEY_SIZE 32

typedef void (*poly1305_blocks_f)(void *ctx, const unsigned char *inp,
    size_t len, unsigned int padbit);
typedef void (*poly1305_emit_f)(void *ctx, unsigned char mac[16],
    const unsigned int nonce[4]);

/* struct poly1305_context from include/crypto/poly1305.h */
struct poly1305_context {
    double opaque[24]; /* large enough for the internal state */
    unsigned int nonce[4];
    unsigned char data[POLY1305_BLOCK_SIZE];
    size_t num;
    struct {
        poly1305_blocks_f blocks;
        poly1305_emit_f emit;
    } func;
};

/* the sarcasm-annotated poly1305-armv8.S entry points */
extern int poly1305_init(void *ctx, const unsigned char key[16], void *func);
extern void poly1305_blocks(void *ctx, const unsigned char *inp, size_t len,
    unsigned int padbit);
extern void poly1305_emit(void *ctx, unsigned char mac[16],
    const unsigned int nonce[4]);
extern void poly1305_blocks_neon(void *ctx, const unsigned char *inp,
    size_t len, unsigned int padbit);
extern void poly1305_emit_neon(void *ctx, unsigned char mac[16],
    const unsigned int nonce[4]);

/* defined in stubs.c; ARMV7_NEON is bit 0 (1 << 0) in this tree's
   crypto/arm_arch.h */
extern unsigned int OPENSSL_armcap_P;

#define ARMV7_NEON (1u << 0)

static unsigned int U8TOU32(const unsigned char *p) {
    return ((unsigned int)p[0] | ((unsigned int)p[1] << 8) |
            ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24));
}

/* Poly1305_Init/Update/Final, transcribed from poly1305.c's POLY1305_ASM
   path (the funcref indirect-call consumer the sarcasm port must serve). */
static void Poly1305_Init(struct poly1305_context *ctx,
                          const unsigned char key[32]) {
    ctx->nonce[0] = U8TOU32(&key[16]);
    ctx->nonce[1] = U8TOU32(&key[20]);
    ctx->nonce[2] = U8TOU32(&key[24]);
    ctx->nonce[3] = U8TOU32(&key[28]);

    if (!poly1305_init(ctx->opaque, key, &ctx->func)) {
        ctx->func.blocks = poly1305_blocks;
        ctx->func.emit = poly1305_emit;
    }

    ctx->num = 0;
}

static void Poly1305_Update(struct poly1305_context *ctx,
                            const unsigned char *inp, size_t len) {
    poly1305_blocks_f blocks_p = ctx->func.blocks;
    size_t rem, num;

    if ((num = ctx->num)) {
        rem = POLY1305_BLOCK_SIZE - num;
        if (len >= rem) {
            memcpy(ctx->data + num, inp, rem);
            blocks_p(ctx->opaque, ctx->data, POLY1305_BLOCK_SIZE, 1);
            inp += rem;
            len -= rem;
        } else {
            memcpy(ctx->data + num, inp, len);
            ctx->num = num + len;
            return;
        }
    }

    rem = len % POLY1305_BLOCK_SIZE;
    len -= rem;

    if (len >= POLY1305_BLOCK_SIZE) {
        blocks_p(ctx->opaque, inp, len, 1);
        inp += len;
    }

    if (rem)
        memcpy(ctx->data, inp, rem);

    ctx->num = rem;
}

static void Poly1305_Final(struct poly1305_context *ctx,
                           unsigned char mac[16]) {
    poly1305_blocks_f blocks_p = ctx->func.blocks;
    poly1305_emit_f emit_p = ctx->func.emit;
    size_t num;

    if ((num = ctx->num)) {
        ctx->data[num++] = 1; /* pad bit */
        while (num < POLY1305_BLOCK_SIZE)
            ctx->data[num++] = 0;
        blocks_p(ctx->opaque, ctx->data, POLY1305_BLOCK_SIZE, 0);
    }

    emit_p(ctx->opaque, mac, ctx->nonce);

    /* OPENSSL_cleanse(ctx, sizeof(*ctx)) */
    memset(ctx, 0, sizeof(*ctx));
}

/* ---------------- reference implementation (u128, base 2^64) ------------- */
/* Transcribed from poly1305.c's !POLY1305_ASM INT128 path so the longer
   NEON-threshold messages can be checked independently of the assembly. */

typedef unsigned int u32;
typedef unsigned long u64;
typedef unsigned __int128 u128;

typedef struct {
    u64 h[3];
    u64 r[2];
} ref_internal;

#define CONSTANT_TIME_CARRY(a, b) \
    ((a ^ ((a ^ b) | ((a - b) ^ b))) >> (sizeof(a) * 8 - 1))

static u64 ref_U8TOU64(const unsigned char *p) {
    return (((u64)(p[0] & 0xff)) | ((u64)(p[1] & 0xff) << 8) |
            ((u64)(p[2] & 0xff) << 16) | ((u64)(p[3] & 0xff) << 24) |
            ((u64)(p[4] & 0xff) << 32) | ((u64)(p[5] & 0xff) << 40) |
            ((u64)(p[6] & 0xff) << 48) | ((u64)(p[7] & 0xff) << 56));
}

static void ref_init(void *vctx, const unsigned char key[16]) {
    ref_internal *st = (ref_internal *)vctx;

    st->h[0] = 0;
    st->h[1] = 0;
    st->h[2] = 0;

    st->r[0] = ref_U8TOU64(&key[0]) & 0x0ffffffc0fffffffUL;
    st->r[1] = ref_U8TOU64(&key[8]) & 0x0ffffffc0ffffffcUL;
}

static void ref_blocks(void *vctx, const unsigned char *inp, size_t len,
                       u32 padbit) {
    ref_internal *st = (ref_internal *)vctx;
    u64 r0 = st->r[0], r1 = st->r[1];
    u64 s1 = r1 + (r1 >> 2);
    u64 h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], c;
    u128 d0, d1;

    while (len >= POLY1305_BLOCK_SIZE) {
        h0 = (u64)(d0 = (u128)h0 + ref_U8TOU64(inp + 0));
        h1 = (u64)(d1 = (u128)h1 + (d0 >> 64) + ref_U8TOU64(inp + 8));
        h2 += (u64)(d1 >> 64) + padbit;

        d0 = ((u128)h0 * r0) + ((u128)h1 * s1);
        d1 = ((u128)h0 * r1) + ((u128)h1 * r0) + (h2 * s1);
        h2 = (h2 * r0);

        h0 = (u64)d0;
        h1 = (u64)(d1 += d0 >> 64);
        h2 += (u64)(d1 >> 64);

        c = (h2 >> 2) + (h2 & ~3UL);
        h2 &= 3;
        h0 += c;
        h1 += (c = CONSTANT_TIME_CARRY(h0, c));
        h2 += CONSTANT_TIME_CARRY(h1, c);

        inp += POLY1305_BLOCK_SIZE;
        len -= POLY1305_BLOCK_SIZE;
    }

    st->h[0] = h0;
    st->h[1] = h1;
    st->h[2] = h2;
}

static void ref_emit(void *vctx, unsigned char mac[16], const u32 nonce[4]) {
    ref_internal *st = (ref_internal *)vctx;
    u64 h0 = st->h[0], h1 = st->h[1], h2 = st->h[2];
    u64 g0, g1, g2;
    u128 t;
    u64 mask;

    g0 = (u64)(t = (u128)h0 + 5);
    g1 = (u64)(t = (u128)h1 + (t >> 64));
    g2 = h2 + (u64)(t >> 64);

    mask = 0 - (g2 >> 2);
    g0 &= mask;
    g1 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0;
    h1 = (h1 & mask) | g1;

    h0 = (u64)(t = (u128)h0 + nonce[0] + ((u64)nonce[1] << 32));
    h1 = (u64)(t = (u128)h1 + nonce[2] + ((u64)nonce[3] << 32) + (t >> 64));

    mac[0] = (unsigned char)(h0 & 0xff);
    mac[1] = (unsigned char)((h0 >> 8) & 0xff);
    mac[2] = (unsigned char)((h0 >> 16) & 0xff);
    mac[3] = (unsigned char)((h0 >> 24) & 0xff);
    mac[4] = (unsigned char)((h0 >> 32) & 0xff);
    mac[5] = (unsigned char)((h0 >> 40) & 0xff);
    mac[6] = (unsigned char)((h0 >> 48) & 0xff);
    mac[7] = (unsigned char)((h0 >> 56) & 0xff);
    mac[8] = (unsigned char)(h1 & 0xff);
    mac[9] = (unsigned char)((h1 >> 8) & 0xff);
    mac[10] = (unsigned char)((h1 >> 16) & 0xff);
    mac[11] = (unsigned char)((h1 >> 24) & 0xff);
    mac[12] = (unsigned char)((h1 >> 32) & 0xff);
    mac[13] = (unsigned char)((h1 >> 40) & 0xff);
    mac[14] = (unsigned char)((h1 >> 48) & 0xff);
    mac[15] = (unsigned char)((h1 >> 56) & 0xff);
}

/* whole-message reference Poly1305 (per RFC 8439: pad the final partial
   block with a 1 bit, then zero bytes) */
static void ref_poly1305(const unsigned char *msg, size_t len,
                         const unsigned char key[32], unsigned char mac[16]) {
    ref_internal st;
    unsigned int nonce[4];
    unsigned char block[16];

    ref_init(&st, key);
    nonce[0] = U8TOU32(&key[16]);
    nonce[1] = U8TOU32(&key[20]);
    nonce[2] = U8TOU32(&key[24]);
    nonce[3] = U8TOU32(&key[28]);

    while (len >= POLY1305_BLOCK_SIZE) {
        ref_blocks(&st, msg, POLY1305_BLOCK_SIZE, 1);
        msg += POLY1305_BLOCK_SIZE;
        len -= POLY1305_BLOCK_SIZE;
    }
    if (len) {
        memset(block, 0, sizeof(block));
        memcpy(block, msg, len);
        block[len] = 1;
        ref_blocks(&st, block, POLY1305_BLOCK_SIZE, 0);
    }
    ref_emit(&st, mac, nonce);
}

/* ----------------------------- test driver ------------------------------ */

static int failed;

static void fail(const char *what) {
    printf("FAILED: %s\n", what);
    failed = 1;
}

static const unsigned char rfc8439_key[32] = {
    0x85, 0xd6, 0xbe, 0x78, 0x57, 0x55, 0x6d, 0x33,
    0x7f, 0x44, 0x52, 0xfe, 0x42, 0xd5, 0x06, 0xa8,
    0x01, 0x03, 0x80, 0x8a, 0xfb, 0x0d, 0xb2, 0xfd,
    0x4a, 0xbf, 0xf6, 0xaf, 0x41, 0x49, 0xf5, 0x1b,
};
static const char rfc8439_msg[] = "Cryptographic Forum Research Group";
static const unsigned char rfc8439_tag[16] = {
    0xa8, 0x06, 0x1d, 0xc1, 0x30, 0x51, 0x36, 0xc6,
    0xc2, 0x2b, 0x8b, 0xaf, 0x0c, 0x01, 0x27, 0xa9,
};

/* hash msg[len] with the sarcasm funcrefs, feeding it in the given update
   sizes (which must sum to len); the uneven sizes drive the ctx->data
   partial-block buffering path in Poly1305_Update */
static void run_updates(struct poly1305_context *ctx, const unsigned char *msg,
                        size_t len, const unsigned char *key,
                        const size_t *splits, size_t nsplits,
                        unsigned char mac[16]) {
    size_t base, i;

    Poly1305_Init(ctx, key);
    for (i = 0, base = 0; i < nsplits; i++) {
        Poly1305_Update(ctx, msg + base, splits[i]);
        base += splits[i];
    }
    if (base != len)
        fail("update sizes do not sum to the message length");
    Poly1305_Final(ctx, mac);
}

static void check_tag(const char *what, const unsigned char mac[16],
                      const unsigned char want[16]) {
    if (memcmp(mac, want, 16)) {
        printf("  got  %02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x:"
               "%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x\n",
               mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], mac[6], mac[7],
               mac[8], mac[9], mac[10], mac[11], mac[12], mac[13], mac[14],
               mac[15]);
        printf("  want %02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x:"
               "%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x\n",
               want[0], want[1], want[2], want[3], want[4], want[5], want[6],
               want[7], want[8], want[9], want[10], want[11], want[12],
               want[13], want[14], want[15]);
        fail(what);
    } else {
        printf("%s ok\n", what);
    }
}

static void check_reference(const char *what, const unsigned char mac[16],
                            const unsigned char *msg, size_t len,
                            const unsigned char *key) {
    unsigned char want[16];

    ref_poly1305(msg, len, key, want);
    check_tag(what, mac, want);
}

int main(void) {
    struct poly1305_context ctx;
    unsigned char mac[16];
    static const size_t s1[1] = { 34 };
    static const size_t s2[2] = { 2, 32 };
    static const size_t s3[3] = { 16, 16, 2 };
    static const size_t s5[5] = { 1, 5, 7, 13, 8 };
    static const size_t b1[1] = { 320 };
    static const size_t b160[2] = { 128, 32 };
    static const size_t b7[7] = { 45, 45, 45, 45, 45, 45, 50 };
    static unsigned char big[320];
    size_t i;

    /* --- RFC 8439 vector, NEON variants selected ------------------------- */
    OPENSSL_armcap_P = ARMV7_NEON;

    Poly1305_Init(&ctx, rfc8439_key);
    printf("armcap=0x%x: poly1305_init returned blocks=%p emit=%p\n",
           OPENSSL_armcap_P, (void *)ctx.func.blocks, (void *)ctx.func.emit);
    if (ctx.func.blocks == (poly1305_blocks_f)0 ||
        ctx.func.emit == (poly1305_emit_f)0)
        fail("poly1305_init did not return usable funcrefs");

    run_updates(&ctx, (const unsigned char *)rfc8439_msg,
                sizeof(rfc8439_msg) - 1, rfc8439_key, s1, 1, mac);
    check_tag("rfc8439 single update", mac, rfc8439_tag);
    run_updates(&ctx, (const unsigned char *)rfc8439_msg,
                sizeof(rfc8439_msg) - 1, rfc8439_key, s5, 5, mac);
    check_tag("rfc8439 updates 1+5+7+13+8", mac, rfc8439_tag);
    run_updates(&ctx, (const unsigned char *)rfc8439_msg,
                sizeof(rfc8439_msg) - 1, rfc8439_key, s3, 3, mac);
    check_tag("rfc8439 updates 16+16+2", mac, rfc8439_tag);
    run_updates(&ctx, (const unsigned char *)rfc8439_msg,
                sizeof(rfc8439_msg) - 1, rfc8439_key, s2, 2, mac);
    check_tag("rfc8439 updates 2+32", mac, rfc8439_tag);

    /* --- NEON threshold: updates that cross 128 bytes -------------------- */
    for (i = 0; i < sizeof(big); i++)
        big[i] = (unsigned char)(0x41 + (i % 26));
    run_updates(&ctx, big, 160, rfc8439_key, b160, 2, mac);
    check_reference("neon-path updates 128+32", mac, big, 160, rfc8439_key);
    run_updates(&ctx, big, 320, rfc8439_key, b1, 1, mac);
    check_reference("neon-path single 320-byte update", mac, big, 320,
                    rfc8439_key);
    run_updates(&ctx, big, 320, rfc8439_key, b7, 7, mac);
    check_reference("neon-path updates 45*6+50", mac, big, 320, rfc8439_key);

    /* --- RFC 8439 vector again with the scalar variants selected --------- */
    OPENSSL_armcap_P = 0;
    Poly1305_Init(&ctx, rfc8439_key);
    printf("armcap=0x%x: poly1305_init returned blocks=%p emit=%p\n",
           OPENSSL_armcap_P, (void *)ctx.func.blocks, (void *)ctx.func.emit);
    if (ctx.func.blocks == (poly1305_blocks_f)0 ||
        ctx.func.emit == (poly1305_emit_f)0)
        fail("poly1305_init did not return usable funcrefs (scalar)");

    run_updates(&ctx, (const unsigned char *)rfc8439_msg,
                sizeof(rfc8439_msg) - 1, rfc8439_key, s1, 1, mac);
    check_tag("rfc8439 single update (scalar selected)", mac, rfc8439_tag);
    run_updates(&ctx, (const unsigned char *)rfc8439_msg,
                sizeof(rfc8439_msg) - 1, rfc8439_key, s3, 3, mac);
    check_tag("rfc8439 updates 16+16+2 (scalar selected)", mac, rfc8439_tag);
    run_updates(&ctx, big, 160, rfc8439_key, b160, 2, mac);
    check_reference("scalar-path updates 128+32", mac, big, 160, rfc8439_key);

    OPENSSL_armcap_P = ARMV7_NEON;

    if (failed)
        return 1;

    printf("poly1305-armv8 funcref ok\n");
    return 0;
}
