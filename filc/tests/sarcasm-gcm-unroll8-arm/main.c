#include <stdio.h>
#include <stdint.h>
#include <string.h>

/* aes-gcm-armv8-unroll8_64.S through the sarcasm arm64 backend: the fused
   GHASH+AES-CTR kernels unroll8_eor3_aes_gcm_{enc,dec}_128_kernel.  The
   kernels take the input length in BITS, return the number of BYTES
   processed, accumulate the GHASH state into *Xi (read-modify-write, 16
   bytes), advance the 16-byte CTR counter block in ivec by one per 16-byte
   block, and read the AES round keys (aes_v8 format, `ldp q...,[x8]`) plus
   the precomputed GHASH table that follows Xi in gcm128.c's context (Xi at
   offset 0, Htable[k] at offset 16+16*k; this kernel multiplies with
   Htable[1..12] at offsets 32..223, and uses the eor3 (FEAT_SHA3) batching
   for the mod-2 reduction).

   Verification strategy: the sarcasm-openssl4 workdir build produces no
   libcrypto.a (only loose .o files) and no aes_v8-format key schedule
   builder is linkable, so this test does not check the kernels against
   OpenSSL's C AES/GHASH.  Instead it verifies the algebraic contract of the
   two kernels against each other and against themselves:

     - CTR construction: enc on all-zero input yields the raw keystream
       K_i = AES_K(ivec+i); enc on nonzero P yields C_i == P_i ^ K_i.
     - the keystream blocks differ per block (the ivec actually advances).
     - dec inverts enc: dec_k(C) == P with the same key schedule/ivec.
     - Xi agreement: enc and dec both GHASH the CIPHERTEXT, so the Xi left
       by enc(C over P) must equal the Xi left by dec(C) from a zero start.
     - Xi liveness: Xi is nonzero and depends on the data and on Htable,
       while the CTR output depends only on key/ivec/counter.
     - return value == bytes processed (128, 256, and a 136-byte call whose
       8-byte tail exercises the masked partial-block store, which must
       preserve the bytes beyond the partial block in the output buffer).
     - ivec advances by one per 16-byte block consumed.
     - determinism: identical repeated calls give identical outputs.

   The AES key schedule and GHASH table are deterministic synthetic patterns:
   every check above only relies on both kernels seeing identical inputs, so
   a real aes_v8 key schedule is not needed. */

extern size_t unroll8_eor3_aes_gcm_enc_128_kernel(
    const unsigned char *inp, unsigned long len_bits, unsigned char *out,
    unsigned long *Xi, unsigned char ivec[16], const void *key);
extern size_t unroll8_eor3_aes_gcm_dec_128_kernel(
    const unsigned char *inp, unsigned long len_bits, unsigned char *out,
    unsigned long *Xi, unsigned char ivec[16], const void *key);

/* struct aes_key_st from include/openssl/aes.h; the 128-bit kernels read
   round-key bytes 0..191 (rk0..rk11) and the 192/256 variants read further,
   so the full 60-word storage is used with every word initialized. */
struct aes_key_st {
    unsigned int rd_key[60];
    int rounds;
};

static struct aes_key_st the_key;

/* Xi[2] followed by Htable[16], i.e. gcm128.c's `u64 Xi[2]; u128 Htable[16];`
   blob.  The GHASH table builder (gcm_init_v8) is not linkable here, so the
   table holds a deterministic pattern; the checks only require the same
   table for the kernels being compared. */
#define BLOB_BYTES (16 + 16 * 16)
static _Alignas(16) unsigned char blob_a[BLOB_BYTES];
static _Alignas(16) unsigned char blob_b[BLOB_BYTES];
static _Alignas(16) unsigned char blob_c[BLOB_BYTES];

/* counter block with the GCM counter word (big endian, bytes 12..15) at 0x100 */
static unsigned char ivec0[16] = {
    0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
    0x99, 0xaa, 0xbb, 0xcc, 0x00, 0x00, 0x01, 0x00,
};
static unsigned char ivec[16];

static unsigned char zero128[128];
static unsigned char plain128[128];
static unsigned char plain256[256];
static unsigned char plain136[144]; /* 136 bytes used, 16-byte padded */
static unsigned char outa[256], outb[256], outc[144], outd[144];
static unsigned char xi_plain128[16]; /* Xi from enc(plain128, table A) */

static unsigned lcg_state = 0x12345678u;
static unsigned lcg(void) {
    lcg_state = lcg_state * 1664525u + 1013904223u;
    return lcg_state;
}

static void fill_pattern(unsigned char *p, size_t n, unsigned seed) {
    size_t i;
    lcg_state = seed;
    for (i = 0; i < n; i++)
        p[i] = (unsigned char)(lcg() >> 24);
}

static void fill_blob(unsigned char *blob, unsigned seed) {
    size_t i;
    lcg_state = seed;
    for (i = 0; i < BLOB_BYTES; i++)
        blob[i] = (unsigned char)(lcg() >> 24);
    memset(blob, 0, 16); /* Xi starts at zero */
}

static unsigned int be32(const unsigned char *p) {
    return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) |
           ((unsigned int)p[2] << 8) | (unsigned int)p[3];
}

static int failed;
static void fail(const char *what) {
    printf("FAILED: %s\n", what);
    failed = 1;
}

int main(void) {
    size_t i, r;

    /* deterministic synthetic aes_v8-style key schedule */
    lcg_state = 0xdeadbeefu;
    for (i = 0; i < 60; i++)
        the_key.rd_key[i] = lcg();
    the_key.rounds = 10;

    fill_pattern(plain128, sizeof(plain128), 0x11111111u);
    fill_pattern(plain256, sizeof(plain256), 0x22222222u);
    fill_pattern(plain136, 136, 0x33333333u);
    memset(plain136 + 136, 0xc3, 8); /* padding past the partial block */

    /* --- keystream: enc over zeros reveals the raw CTR pad -------------- */
    memcpy(ivec, ivec0, 16);
    fill_blob(blob_a, 0xaaaa0001u);
    r = unroll8_eor3_aes_gcm_enc_128_kernel(zero128, 128 * 8, outa,
                                            (unsigned long *)blob_a, ivec,
                                            &the_key);
    if (r != 128)
        fail("enc(zeros,128) return != 128");
    if (!memcmp(outa, outa + 16, 16))
        fail("keystream block 0 == block 1 (counter not advancing)");
    {
        unsigned int ctr = be32(ivec + 12);
        if (ctr != 0x100u + 8)
            fail("enc(zeros,128) ivec counter != base+8");
    }

    /* --- CTR construction: C == P ^ K ----------------------------------- */
    memcpy(ivec, ivec0, 16);
    fill_blob(blob_a, 0xaaaa0001u); /* same table as the keystream run */
    r = unroll8_eor3_aes_gcm_enc_128_kernel(plain128, 128 * 8, outb,
                                            (unsigned long *)blob_a, ivec,
                                            &the_key);
    if (r != 128)
        fail("enc(P,128) return != 128");
    for (i = 0; i < 128; i++) {
        if (outb[i] != (unsigned char)(plain128[i] ^ outa[i])) {
            fail("ciphertext != plaintext ^ keystream (CTR construction)");
            break;
        }
    }
    {
        unsigned int ctr = be32(ivec + 12);
        if (ctr != 0x100u + 8)
            fail("enc(P,128) ivec counter != base+8");
    }
    /* the GHASH state must be nonzero and depend on the data */
    {
        unsigned long xi = blob_a[0] | blob_a[1];
        if (xi == 0)
            fail("Xi after enc is zero (GHASH path dead)");
    }
    memcpy(xi_plain128, blob_a, 16);

    /* --- round trip and Xi agreement ------------------------------------ */
    memcpy(ivec, ivec0, 16);
    fill_blob(blob_b, 0xaaaa0001u); /* same table as the enc runs */
    r = unroll8_eor3_aes_gcm_dec_128_kernel(outb, 128 * 8, outa,
                                            (unsigned long *)blob_b, ivec,
                                            &the_key);
    if (r != 128)
        fail("dec(C,128) return != 128");
    if (memcmp(outa, plain128, 128))
        fail("dec(enc(P)) != P (round trip)");
    if (memcmp(blob_a, blob_b, 16))
        fail("Xi(enc over C) != Xi(dec over C)");
    {
        unsigned int ctr = be32(ivec + 12);
        if (ctr != 0x100u + 8)
            fail("dec(C,128) ivec counter != base+8");
    }

    /* --- CTR independent of Htable, GHASH dependent on Htable ----------- */
    {
        unsigned char xi_first[16];
        memcpy(ivec, ivec0, 16);
        fill_blob(blob_c, 0xbbbb0002u); /* different table than blob_a/b */
        r = unroll8_eor3_aes_gcm_enc_128_kernel(plain128, 128 * 8, outa,
                                                (unsigned long *)blob_c, ivec,
                                                &the_key);
        if (r != 128)
            fail("enc(P,128) with different Htable return != 128");
        if (memcmp(outa, outb, 128))
            fail("ciphertext depends on the GHASH table (it must not)");
        if (!memcmp(blob_c, blob_a, 16))
            fail("Xi does not depend on the GHASH table");
        memcpy(xi_first, blob_c, 16);
        /* identical repeat from a fresh state must be fully deterministic */
        memcpy(ivec, ivec0, 16);
        fill_blob(blob_c, 0xbbbb0002u);
        r = unroll8_eor3_aes_gcm_enc_128_kernel(plain128, 128 * 8, outa,
                                                (unsigned long *)blob_c, ivec,
                                                &the_key);
        if (r != 128)
            fail("enc(P,128) repeat return != 128");
        if (memcmp(outa, outb, 128))
            fail("enc is not deterministic");
        if (memcmp(blob_c, xi_first, 16))
            fail("Xi after repeat != Xi after first identical call");
    }

    /* --- Xi depends on the plaintext ------------------------------------ */
    {
        unsigned char alt[128];
        fill_pattern(alt, sizeof(alt), 0x44444444u);
        memcpy(ivec, ivec0, 16);
        fill_blob(blob_a, 0xaaaa0001u);
        r = unroll8_eor3_aes_gcm_enc_128_kernel(alt, 128 * 8, outa,
                                                (unsigned long *)blob_a, ivec,
                                                &the_key);
        if (r != 128)
            fail("enc(alt,128) return != 128");
        if (!memcmp(blob_a, xi_plain128, 16))
            fail("Xi does not depend on the data (GHASH path dead)");
    }

    /* --- 256 bytes: main loop + tail, ivec +16 -------------------------- */
    memcpy(ivec, ivec0, 16);
    fill_blob(blob_a, 0xaaaa0001u);
    r = unroll8_eor3_aes_gcm_enc_128_kernel(plain256, 256 * 8, outa,
                                            (unsigned long *)blob_a, ivec,
                                            &the_key);
    if (r != 256)
        fail("enc(P,256) return != 256");
    {
        unsigned int ctr = be32(ivec + 12);
        if (ctr != 0x100u + 16)
            fail("enc(P,256) ivec counter != base+16");
    }
    memcpy(ivec, ivec0, 16);
    fill_blob(blob_b, 0xaaaa0001u);
    r = unroll8_eor3_aes_gcm_dec_128_kernel(outa, 256 * 8, outb,
                                            (unsigned long *)blob_b, ivec,
                                            &the_key);
    if (r != 256)
        fail("dec(C,256) return != 256");
    if (memcmp(outb, plain256, 256))
        fail("dec(enc(P,256)) != P (round trip)");
    if (memcmp(blob_a, blob_b, 16))
        fail("Xi(enc,256) != Xi(dec,256) (main loop + tail paths disagree)");
    {
        unsigned int ctr = be32(ivec + 12);
        if (ctr != 0x100u + 16)
            fail("dec(C,256) ivec counter != base+16");
    }

    /* --- 136 bytes: masked partial-block tail --------------------------- */
    memset(outc, 0xa5, sizeof(outc));
    memcpy(ivec, ivec0, 16);
    fill_blob(blob_a, 0xaaaa0001u);
    r = unroll8_eor3_aes_gcm_enc_128_kernel(plain136, 136 * 8, outc,
                                            (unsigned long *)blob_a, ivec,
                                            &the_key);
    if (r != 136)
        fail("enc(P,136) return != 136");
    for (i = 136; i < sizeof(outc); i++) {
        if (outc[i] != 0xa5) {
            fail("partial-block store clobbered bytes beyond len");
            break;
        }
    }
    {
        unsigned int ctr = be32(ivec + 12);
        if (ctr != 0x100u + 9)
            fail("enc(P,136) ivec counter != base+9 (8 blocks + partial)");
    }
    memset(outd, 0xa5, sizeof(outd));
    memcpy(ivec, ivec0, 16);
    fill_blob(blob_b, 0xaaaa0001u);
    r = unroll8_eor3_aes_gcm_dec_128_kernel(outc, 136 * 8, outd,
                                            (unsigned long *)blob_b, ivec,
                                            &the_key);
    if (r != 136)
        fail("dec(C,136) return != 136");
    if (memcmp(outd, plain136, 136))
        fail("dec(enc(P,136)) != P (partial-block round trip)");
    for (i = 136; i < sizeof(outd); i++) {
        if (outd[i] != 0xa5) {
            fail("partial-block dec store clobbered bytes beyond len");
            break;
        }
    }
    if (memcmp(blob_a, blob_b, 16))
        fail("Xi(enc,136) != Xi(dec,136) (masked tail paths disagree)");
    {
        unsigned int ctr = be32(ivec + 12);
        if (ctr != 0x100u + 9)
            fail("dec(C,136) ivec counter != base+9 (8 blocks + partial)");
    }

    if (failed)
        return 1;

    printf("unroll8_eor3_aes_gcm_enc_128_kernel ok\n");
    printf("unroll8_eor3_aes_gcm_dec_128_kernel ok\n");
    return 0;
}
