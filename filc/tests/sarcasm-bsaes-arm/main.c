/* bsaes-armv8.S through sarcasm: exercises the round-F restructured
   ossl_bsaes_xts_encrypt / ossl_bsaes_xts_decrypt (which consume the .rodata
   .Lxts_magic constant and keep their tweak chain, initial tweak and
   short-block scratch in GC .alloca regions), plus ossl_bsaes_cbc_encrypt and
   ossl_bsaes_ctr32_encrypt_blocks.

   Semantics mirrored from the assembly and from OpenSSL's C callers:
   - ossl_bsaes_xts_encrypt/decrypt(inp, out, len, key1, key2, iv): standard
     XTS.  T0 = E_key2(iv); C_i = E_key1(P_i ^ T_i) ^ T_i; T_{i+1} = T_i << 1
     in GF(2^128) (0x87 reduction, the convention CRYPTO_xts128_encrypt uses).
     The encrypt path takes AES_set_encrypt_key schedules for key1 and key2;
     the decrypt path takes an AES_set_decrypt_key schedule for key1 (exactly
     like cipher_aes_xts_hw.c's XTS_SET_KEY_FN wiring).  The reference here is
     a byte-wise transcription of crypto/modes/xts128.c, including the
     ciphertext-stealing tails, so both multiple-of-16 and stealing lengths
     are checked.
   - ossl_bsaes_cbc_encrypt(inp, out, len, key, iv, enc): the assembly only
     implements CBC *decryption* ("it is up to the caller to make sure we are
     called with enc == 0" -- with len >= 128 the enc flag is never inspected,
     so enc=1 there would decrypt; upstream's C caller never does that).  Like
     the provider's BSAES_CBC wiring, the decryption must be handed an
     AES_set_decrypt_key schedule.  This test drives enc=0 with len >= 128
     (the bit-sliced path, including the IV-writeback chaining contract), and
     drives enc=1 and short len < 128 only through the AES_cbc_encrypt
     fallback branch, whose implementation lives in stubs.c.
   - ossl_bsaes_ctr32_encrypt_blocks(inp, out, blocks, key, ctr): `blocks` is
     a 16-byte-block COUNT (the C forwarder multiplies by 16), not bytes.  The
     counter is a big-endian block whose low 32 bits increment per block; the
     counter buffer is not written back.  Fewer than 8 blocks takes the
     AES_encrypt-per-block short path, which this test also covers.

   The driver's AES primitive (stubs.c) is validated against FIPS-197 vectors
   before the mode comparisons run. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AES_MAXNR 14

typedef struct aes_key_st {
    unsigned int rd_key[4 * (AES_MAXNR + 1)];
    int rounds;
} AES_KEY;

int AES_set_encrypt_key(const unsigned char *userKey, const int bits,
                        AES_KEY *key);
int AES_set_decrypt_key(const unsigned char *userKey, const int bits,
                        AES_KEY *key);
void AES_encrypt(const unsigned char *in, unsigned char *out,
                 const AES_KEY *key);
void AES_decrypt(const unsigned char *in, unsigned char *out,
                 const AES_KEY *key);
void AES_cbc_encrypt(const unsigned char *in, unsigned char *out, size_t len,
                     const AES_KEY *key, unsigned char *ivec, const int enc);

void ossl_bsaes_cbc_encrypt(const unsigned char *inp, unsigned char *out,
                            size_t len, const AES_KEY *key, unsigned char *iv,
                            int enc);
void ossl_bsaes_ctr32_encrypt_blocks(const unsigned char *inp,
                                     unsigned char *out, size_t blocks,
                                     const AES_KEY *key,
                                     const unsigned char *counter);
void ossl_bsaes_xts_encrypt(const unsigned char *inp, unsigned char *out,
                            size_t len, const AES_KEY *key1,
                            const AES_KEY *key2, const unsigned char *iv);
void ossl_bsaes_xts_decrypt(const unsigned char *inp, unsigned char *out,
                            size_t len, const AES_KEY *key1,
                            const AES_KEY *key2, const unsigned char *iv);

#define MAX_LEN 4096

static unsigned char pt_buf[MAX_LEN];
static unsigned char ref_buf[MAX_LEN];
static unsigned char ref_ct[MAX_LEN];
static unsigned char asm_buf[MAX_LEN];
static int failures = 0;

static void fill_pt(size_t n) {
    unsigned int x = 0x12345678u;
    size_t i;
    for (i = 0; i < n; ++i) {
        x = x * 1664525u + 1013904223u;
        pt_buf[i] = (unsigned char)(x >> 16);
    }
}

static void hexdump(const unsigned char *p, size_t n) {
    size_t i;
    for (i = 0; i < n; ++i)
        printf("%02x", p[i]);
    printf("\n");
}

static void expect(const char *what, const unsigned char *got,
                   const unsigned char *want, size_t n) {
    if (memcmp(got, want, n)) {
        printf("%s MISMATCH (len %lu)\n  got : ", what, (unsigned long)n);
        hexdump(got, n < 32 ? n : 32);
        printf("  want: ");
        hexdump(want, n < 32 ? n : 32);
        ++failures;
    }
}

/* Reference XTS, a byte-wise transcription of crypto/modes/xts128.c (the
   little-endian tweak update form, which is what the assembly implements:
   bits flow toward higher byte indexes with a 0x87 reduction into byte 0). */
static void tweak_double_std(unsigned char t[16]) {
    unsigned carry = t[15] >> 7;
    int i;
    for (i = 15; i > 0; --i)
        t[i] = (unsigned char)((t[i] << 1) | (t[i - 1] >> 7));
    t[0] = (unsigned char)(t[0] << 1);
    if (carry)
        t[0] ^= 0x87;
}

typedef void (*block_fn)(const unsigned char *, unsigned char *, const void *);

static int xts_ref(const unsigned char *in, unsigned char *out, size_t len,
                   block_fn block1, block_fn block2, const void *key1,
                   const void *key2, const unsigned char iv[16], int enc) {
    unsigned char tweak[16], scratch[16], tweak1[16];
    size_t i;
    unsigned j;

    if (len < 16) {
        printf("xts_ref called with len < 16\n");
        exit(1);
    }
    memcpy(tweak, iv, 16);
    block2(tweak, tweak, key2);
    if (!enc && (len % 16))
        len -= 16;
    while (len >= 16) {
        for (i = 0; i < 16; ++i)
            scratch[i] = (unsigned char)(in[i] ^ tweak[i]);
        block1(scratch, scratch, key1);
        for (i = 0; i < 16; ++i)
            scratch[i] ^= tweak[i];
        memcpy(out, scratch, 16);
        in += 16;
        out += 16;
        len -= 16;
        if (len == 0)
            return 0;
        tweak_double_std(tweak);
    }
    if (enc) {
        for (i = 0; i < len; ++i) {
            unsigned char c = in[i];
            out[i] = scratch[i];
            scratch[i] = c;
        }
        for (j = 0; j < 16; ++j)
            scratch[j] ^= tweak[j];
        block1(scratch, scratch, key1);
        for (j = 0; j < 16; ++j)
            scratch[j] ^= tweak[j];
        memcpy(out - 16, scratch, 16);
    } else {
        memcpy(tweak1, tweak, 16);
        tweak_double_std(tweak1);
        for (i = 0; i < 16; ++i)
            scratch[i] = (unsigned char)(in[i] ^ tweak1[i]);
        block1(scratch, scratch, key1);
        for (i = 0; i < 16; ++i)
            scratch[i] ^= tweak1[i];
        for (i = 0; i < len; ++i) {
            unsigned char c = in[16 + i];
            out[16 + i] = scratch[i];
            scratch[i] = c;
        }
        for (j = 0; j < 16; ++j)
            scratch[j] ^= tweak[j];
        block1(scratch, scratch, key1);
        for (j = 0; j < 16; ++j)
            scratch[j] ^= tweak[j];
        memcpy(out, scratch, 16);
    }
    return 0;
}

static void aes_enc_block(const unsigned char *in, unsigned char *out,
                          const void *key) {
    AES_encrypt(in, out, (const AES_KEY *)key);
}

static void aes_dec_block(const unsigned char *in, unsigned char *out,
                          const void *key) {
    AES_decrypt(in, out, (const AES_KEY *)key);
}

/* FIPS-197 appendix C vectors: these validate the C block cipher in stubs.c
   that the reference modes (and the assembly's fallback paths) rely on. */
static void test_reference_vectors(void) {
    static const unsigned char k128[16] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f
    };
    static const unsigned char k256[32] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
        0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f
    };
    static const unsigned char block[16] = {
        0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
        0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff
    };
    static const unsigned char want128[16] = {
        0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
        0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a
    };
    static const unsigned char want256[16] = {
        0x8e, 0xa2, 0xb7, 0xca, 0x51, 0x67, 0x45, 0xbf,
        0xea, 0xfc, 0x49, 0x90, 0x4b, 0x49, 0x60, 0x89
    };
    AES_KEY key, dkey;
    unsigned char out[16], back[16];

    AES_set_encrypt_key(k128, 128, &key);
    AES_encrypt(block, out, &key);
    expect("FIPS-197 AES-128 encrypt", out, want128, 16);
    AES_set_decrypt_key(k128, 128, &dkey);
    AES_decrypt(out, back, &dkey);
    expect("FIPS-197 AES-128 decrypt", back, block, 16);

    AES_set_encrypt_key(k256, 256, &key);
    AES_encrypt(block, out, &key);
    expect("FIPS-197 AES-256 encrypt", out, want256, 16);
    AES_set_decrypt_key(k256, 256, &dkey);
    AES_decrypt(out, back, &dkey);
    expect("FIPS-197 AES-256 decrypt", back, block, 16);
    if (failures) {
        printf("reference AES is broken, aborting\n");
        exit(1);
    }
}

/* XTS-AES-256 (key1/data and key2/tweak both 256-bit).  Encryption is checked
   over lengths that hit the main 8-block loop (4096, 256), the exact-8-block
   boundary (128), the short 1..7 block path (64, 16 -- the 16-byte case also
   exercises the AES_encrypt delegation in .Lxts_enc_1) and both ciphertext
   stealing tails (137: main loop + steal; 73: short path + steal).

   Decryption is checked over 16/17/25 bytes (the single-block path delegates
   to AES_decrypt and the 17/25-byte cases add the ciphertext stealing tail)
   and over the multi-block kernel path (128/137/256/4096 bytes), which also
   matches the reference now that the round-0 key fixup in
   ossl_bsaes_xts_decrypt reads/writes [fil_bsaes_ks] (the first cut of the
   round-F restructure left the fixup on [sp], miscompiling every
   kernel-decrypted block; the fix went unnoticed upstream because the bsaes
   decrypt paths are unreachable on real aarch64 hardware, where the
   HWAES/aes_v8 paths win whenever ARMv8 AES is present.  Note the stale-[sp]
   variant failed with wrong data rather than a crash or a sarcasm error,
   because sarcasm silently drops bare [sp]-relative q-register loads/stores
   from the source, which silently removed the fixup entirely). */
static const unsigned char xts_key1[32] = {
    0x27, 0x18, 0x28, 0x18, 0x28, 0x45, 0x90, 0x45,
    0x23, 0x53, 0x60, 0x28, 0x74, 0x71, 0x35, 0x26,
    0x62, 0x49, 0x77, 0x57, 0x24, 0x70, 0x93, 0x69,
    0x99, 0x59, 0x57, 0x49, 0x66, 0x96, 0x76, 0x27
};
static const unsigned char xts_key2[32] = {
    0x31, 0x41, 0x59, 0x26, 0x53, 0x58, 0x97, 0x93,
    0x23, 0x84, 0x62, 0x64, 0x33, 0x83, 0x27, 0x95,
    0x02, 0x88, 0x41, 0x97, 0x16, 0x93, 0x99, 0x37,
    0x51, 0x05, 0x82, 0x09, 0x74, 0x94, 0x45, 0x92
};
static const unsigned char xts_iv[16] = {
    0x9f, 0x48, 0xe1, 0xc0, 0x5a, 0x1d, 0x77, 0x3b,
    0x02, 0xd6, 0x8a, 0x4c, 0xbb, 0x19, 0xe5, 0x70
};

static void run_xts_encrypt(size_t len) {
    AES_KEY k1e, k2;
    unsigned char iv[16];
    char what[128];

    AES_set_encrypt_key(xts_key1, 256, &k1e);
    AES_set_encrypt_key(xts_key2, 256, &k2);

    fill_pt(len);
    memcpy(iv, xts_iv, 16);
    xts_ref(pt_buf, ref_ct, len, aes_enc_block, aes_enc_block, &k1e, &k2, iv,
            1);
    memcpy(iv, xts_iv, 16);
    ossl_bsaes_xts_encrypt(pt_buf, asm_buf, len, &k1e, &k2, iv);
    snprintf(what, sizeof(what), "bsaes xts_encrypt %lu",
             (unsigned long)len);
    expect(what, asm_buf, ref_ct, len);
}

static void run_xts_decrypt(size_t len) {
    AES_KEY k1d, k1e, k2;
    unsigned char iv[16];
    char what[128];

    /* The decrypt path consumes an AES_set_decrypt_key schedule for the data
       key (matching cipher_aes_xts_hw.c's XTS_SET_KEY_FN), the encrypt path
       an AES_set_encrypt_key one, and key2 is always an encrypt schedule. */
    AES_set_encrypt_key(xts_key1, 256, &k1e);
    AES_set_decrypt_key(xts_key1, 256, &k1d);
    AES_set_encrypt_key(xts_key2, 256, &k2);

    /* reference ciphertext for this length */
    fill_pt(len);
    memcpy(iv, xts_iv, 16);
    xts_ref(pt_buf, ref_ct, len, aes_enc_block, aes_enc_block, &k1e, &k2, iv,
            1);

    /* asm decrypt vs reference decrypt */
    memcpy(iv, xts_iv, 16);
    xts_ref(ref_ct, ref_buf, len, aes_dec_block, aes_enc_block, &k1d, &k2, iv,
            0);
    expect("xts reference roundtrip", ref_buf, pt_buf, len);
    memcpy(iv, xts_iv, 16);
    ossl_bsaes_xts_decrypt(ref_ct, asm_buf, len, &k1d, &k2, iv);
    snprintf(what, sizeof(what), "bsaes xts_decrypt %lu",
             (unsigned long)len);
    expect(what, asm_buf, pt_buf, len);

    /* round trip through the assembly itself */
    memcpy(iv, xts_iv, 16);
    ossl_bsaes_xts_encrypt(pt_buf, asm_buf, len, &k1e, &k2, iv);
    memcpy(iv, xts_iv, 16);
    ossl_bsaes_xts_decrypt(asm_buf, ref_buf, len, &k1d, &k2, iv);
    snprintf(what, sizeof(what), "bsaes xts roundtrip %lu",
             (unsigned long)len);
    expect(what, ref_buf, pt_buf, len);
}

/* CBC: the bit-sliced assembly path is decrypt-only (enc must be 0), so the
   512-byte case chains two 256-byte calls through the IV the assembly writes
   back (last ciphertext block, per the "continuing after an earlier call"
   contract).  The len < 128 fallback branch (both enc values) runs through
   AES_cbc_encrypt in stubs.c and is compared to the same reference. */
static void ref_cbc(const unsigned char *in, unsigned char *out, size_t len,
                    const AES_KEY *key, const unsigned char iv[16], int enc) {
    unsigned char prev[16], tmp[16];
    size_t n;
    int i;

    memcpy(prev, iv, 16);
    if (enc) {
        for (n = 0; n + 16 <= len; n += 16) {
            for (i = 0; i < 16; ++i)
                tmp[i] = (unsigned char)(in[n + i] ^ prev[i]);
            AES_encrypt(tmp, out + n, key);
            memcpy(prev, out + n, 16);
        }
    } else {
        for (n = 0; n + 16 <= len; n += 16) {
            AES_decrypt(in + n, tmp, key);
            for (i = 0; i < 16; ++i)
                out[n + i] = (unsigned char)(tmp[i] ^ prev[i]);
            memcpy(prev, in + n, 16);
        }
    }
}

static const unsigned char cbc_key[16] = {
    0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
    0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c
};
static const unsigned char cbc_iv[16] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
    0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f
};

static void run_cbc(void) {
    AES_KEY ek, dk;
    unsigned char iv_copy[16];
    const size_t len = 512; /* two chained 256-byte bsaes calls */

    /* The assembly's CBC path is decrypt-only, and like the provider's
       BSAES_CBC wiring it must be handed an AES_set_decrypt_key schedule;
       the enc=1 fallback tail passes the key straight to AES_cbc_encrypt, so
       the encrypt direction carries an AES_set_encrypt_key schedule. */
    AES_set_encrypt_key(cbc_key, 128, &ek);
    AES_set_decrypt_key(cbc_key, 128, &dk);
    fill_pt(len);
    ref_cbc(pt_buf, ref_ct, len, &ek, cbc_iv, 1);

    /* first 256-byte decryption through the bit-sliced path */
    memcpy(iv_copy, cbc_iv, 16);
    ossl_bsaes_cbc_encrypt(ref_ct, asm_buf, 256, &dk, iv_copy, 0);
    expect("bsaes cbc decrypt 256 (first call)", asm_buf, pt_buf, 256);
    /* the IV must come back as the last ciphertext block consumed */
    expect("bsaes cbc iv update (call 1)", iv_copy, ref_ct + 240, 16);
    /* second chained call starts from the returned IV */
    ossl_bsaes_cbc_encrypt(ref_ct + 256, asm_buf, 256, &dk, iv_copy, 0);
    expect("bsaes cbc decrypt 256 (chained call)", asm_buf, pt_buf + 256,
           256);
    expect("bsaes cbc iv update (call 2)", iv_copy, ref_ct + 496, 16);

    /* 128 bytes exactly: the boundary length, still on the bsaes path */
    memcpy(iv_copy, cbc_iv, 16);
    ossl_bsaes_cbc_encrypt(ref_ct, asm_buf, 128, &dk, iv_copy, 0);
    expect("bsaes cbc decrypt 128", asm_buf, pt_buf, 128);
    expect("bsaes cbc iv update (128)", iv_copy, ref_ct + 112, 16);

    /* fallback branch: len < 128 and enc = 1 go through AES_cbc_encrypt */
    memcpy(iv_copy, cbc_iv, 16);
    ossl_bsaes_cbc_encrypt(ref_ct, asm_buf, 64, &dk, iv_copy, 0);
    expect("bsaes cbc fallback decrypt 64", asm_buf, pt_buf, 64);
    expect("bsaes cbc fallback iv update (dec)", iv_copy, ref_ct + 48, 16);
    memcpy(iv_copy, cbc_iv, 16);
    ossl_bsaes_cbc_encrypt(pt_buf, asm_buf, 64, &ek, iv_copy, 1);
    expect("bsaes cbc fallback encrypt 64", asm_buf, ref_ct, 64);
    expect("bsaes cbc fallback iv update (enc)", iv_copy, ref_ct + 48, 16);
}

/* CTR-128: the assembly takes a block count and increments the low 32 bits
   (big-endian) of the counter per block; the counter buffer is not written
   back.  blocks=16 exercises the main loop, blocks=17 the loop + 1-block
   tail, and blocks=4 the AES_encrypt-per-block short path. */
static const unsigned char ctr_iv[16] = {
    0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7,
    0xf8, 0xf9, 0xfa, 0xfb, 0x00, 0x00, 0x00, 0x01
};

static void ref_ctr(const unsigned char *in, unsigned char *out,
                    size_t blocks, const AES_KEY *key,
                    const unsigned char iv[16]) {
    unsigned char ctr[16], ks[16];
    unsigned int c32;
    size_t j;
    int i;

    memcpy(ctr, iv, 16);
    for (j = 0; j < blocks; ++j) {
        AES_encrypt(ctr, ks, key);
        for (i = 0; i < 16; ++i)
            out[16 * j + i] = (unsigned char)(in[16 * j + i] ^ ks[i]);
        c32 = ((unsigned int)ctr[12] << 24) | ((unsigned int)ctr[13] << 16) |
              ((unsigned int)ctr[14] << 8) | (unsigned int)ctr[15];
        c32 += 1;
        ctr[12] = (unsigned char)(c32 >> 24);
        ctr[13] = (unsigned char)(c32 >> 16);
        ctr[14] = (unsigned char)(c32 >> 8);
        ctr[15] = (unsigned char)c32;
    }
}

static void run_ctr(size_t blocks) {
    static const unsigned char k[16] = {
        0x60, 0x3d, 0xeb, 0x10, 0x15, 0xca, 0x71, 0xbe,
        0x2b, 0x73, 0xae, 0xf0, 0x85, 0x7d, 0x77, 0x81
    };
    AES_KEY key;
    unsigned char ctr_copy[16];
    char what[128];
    size_t len = blocks * 16;

    AES_set_encrypt_key(k, 128, &key);
    fill_pt(len);
    ref_ctr(pt_buf, ref_ct, blocks, &key, ctr_iv);

    memcpy(ctr_copy, ctr_iv, 16);
    ossl_bsaes_ctr32_encrypt_blocks(pt_buf, asm_buf, blocks, &key, ctr_copy);
    snprintf(what, sizeof(what), "bsaes ctr32 %lu blocks",
             (unsigned long)blocks);
    expect(what, asm_buf, ref_ct, len);

    /* the assembly must leave the counter buffer alone (it takes it by
       value; upstream's C caller re-derives the next value itself) */
    expect("bsaes ctr32 counter untouched", ctr_copy, ctr_iv, 16);

    /* and the keystream must be identical when re-derived: encrypting the
       reference ciphertext must give back the plaintext */
    memcpy(ctr_copy, ctr_iv, 16);
    ossl_bsaes_ctr32_encrypt_blocks(ref_ct, asm_buf, blocks, &key, ctr_copy);
    snprintf(what, sizeof(what), "bsaes ctr32 decrypt %lu blocks",
             (unsigned long)blocks);
    expect(what, asm_buf, pt_buf, len);
}

int main(void) {
    size_t enc_lens[] = { 4096, 256, 128, 64, 16, 137, 73 };
    size_t dec_lens[] = { 16, 17, 25, 128, 137, 256, 4096 };
    size_t ctr_blocks[] = { 16, 17, 8, 4 };
    size_t i;

    test_reference_vectors();
    for (i = 0; i < sizeof(enc_lens) / sizeof(enc_lens[0]); ++i)
        run_xts_encrypt(enc_lens[i]);
    for (i = 0; i < sizeof(dec_lens) / sizeof(dec_lens[0]); ++i)
        run_xts_decrypt(dec_lens[i]);
    run_cbc();
    for (i = 0; i < sizeof(ctr_blocks) / sizeof(ctr_blocks[0]); ++i)
        run_ctr(ctr_blocks[i]);

    if (failures) {
        printf("bsaes FAILED (%d mismatches)\n", failures);
        return 1;
    }
    printf("bsaes ok\n");
    return 0;
}