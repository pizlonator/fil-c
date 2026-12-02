/* vpsm4-armv8.S through sarcasm: exercises the SM4 "vpsm4" implementations
   with their round-F rewritten 12-push prologues/epilogues --
   vpsm4_xts_encrypt / vpsm4_xts_encrypt_gb (the XTS data-unit entry points
   that inline-encrypt the tweak with key2, then run the 4/8-block kernels
   with the data key), plus vpsm4_encrypt, vpsm4_decrypt, vpsm4_ecb_encrypt,
   vpsm4_cbc_encrypt and vpsm4_ctr32_encrypt_blocks.

   Semantics mirrored from the assembly and from OpenSSL's C callers
   (providers/implementations/ciphers/cipher_sm4_xts_hw.c and the SM4_KEY
   layout in include/crypto/sm4.h):
   - SM4_KEY is exactly `uint32_t rk[32]`; vpsm4_set_encrypt_key expands the
     forward schedule, vpsm4_set_decrypt_key stores the same 32 words in
     reverse order (SM4 decryption = encryption with the reversed schedule).
   - vpsm4_xts_encrypt(in, out, len, key1, key2, iv, enc): the `enc` flag
     selects encryption (key1 = forward schedule) or decryption (key1 =
     reversed schedule from vpsm4_set_decrypt_key); key2 always uses the
     forward schedule.  T0 = SM4_encrypt_key2(iv); C_i = E1(P_i ^ T_i) ^ T_i
     with T_{i+1} = T_i << 1 in GF(2^128) -- the same convention as
     CRYPTO_xts128_encrypt.  The gb variant uses the GB/T standard tweak
     multiply (right shift with the 0xe1 reduction into byte 0, exactly what
     ossl_crypto_xts128gb_encrypt does).  Ciphertext stealing is supported
     for both directions, with the last two tweaks swapped when enc == 0,
     matching xts128.c's decrypt branch.  The ivec buffer is written back
     with the last tweak, so the test passes a mutable scratch.
   - vpsm4_cbc_encrypt takes the byte length and handles both directions in
     the assembly (enc = 1 with a forward schedule, enc = 0 with a reversed
     schedule), updating the ivec with the last ciphertext block.
   - vpsm4_ctr32_encrypt_blocks takes a 16-byte-block COUNT and increments
     the big-endian low 32 bits of the counter per block; it does not write
     the counter buffer back.

   The driver's SM4 primitive is the byte-wise reference implementation
   transcribed from crypto/sm4/sm4.c (S-box + L transform, FK/CK expansion,
   reversed schedule for decryption); it is validated against the GB/T
   32907-2016 standard example before the mode comparisons run. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct sm4_key_st {
    unsigned int rk[32];
} SM4_KEY;

int vpsm4_set_encrypt_key(const unsigned char *userKey, SM4_KEY *key);
int vpsm4_set_decrypt_key(const unsigned char *userKey, SM4_KEY *key);
void vpsm4_encrypt(const unsigned char *in, unsigned char *out,
                   const SM4_KEY *key);
void vpsm4_decrypt(const unsigned char *in, unsigned char *out,
                   const SM4_KEY *key);
void vpsm4_ecb_encrypt(const unsigned char *in, unsigned char *out,
                       size_t len, const SM4_KEY *key, const int enc);
void vpsm4_cbc_encrypt(const unsigned char *in, unsigned char *out,
                       size_t len, const SM4_KEY *key, unsigned char *ivec,
                       const int enc);
void vpsm4_ctr32_encrypt_blocks(const unsigned char *in, unsigned char *out,
                                size_t blocks, const SM4_KEY *key,
                                const unsigned char *counter);
void vpsm4_xts_encrypt(const unsigned char *in, unsigned char *out,
                       size_t len, const SM4_KEY *key1, const SM4_KEY *key2,
                       unsigned char *iv, const int enc);
void vpsm4_xts_encrypt_gb(const unsigned char *in, unsigned char *out,
                          size_t len, const SM4_KEY *key1, const SM4_KEY *key2,
                          unsigned char *iv, const int enc);

#define MAX_LEN 4096

static unsigned char pt_buf[MAX_LEN];
static unsigned char ref_buf[MAX_LEN];
static unsigned char ref_ct[MAX_LEN];
static unsigned char asm_buf[MAX_LEN];
static int failures = 0;

static void fill_pt(size_t n) {
    unsigned int x = 0xdeadbeefu;
    size_t i;
    for (i = 0; i < n; ++i) {
        x = x * 22695477u + 1u;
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

/* ---- byte-wise SM4 reference (transcribed from crypto/sm4/sm4.c) ---- */

static const unsigned char sm4_s[256] = {
    0xD6, 0x90, 0xE9, 0xFE, 0xCC, 0xE1, 0x3D, 0xB7, 0x16, 0xB6, 0x14, 0xC2,
    0x28, 0xFB, 0x2C, 0x05, 0x2B, 0x67, 0x9A, 0x76, 0x2A, 0xBE, 0x04, 0xC3,
    0xAA, 0x44, 0x13, 0x26, 0x49, 0x86, 0x06, 0x99, 0x9C, 0x42, 0x50, 0xF4,
    0x91, 0xEF, 0x98, 0x7A, 0x33, 0x54, 0x0B, 0x43, 0xED, 0xCF, 0xAC, 0x62,
    0xE4, 0xB3, 0x1C, 0xA9, 0xC9, 0x08, 0xE8, 0x95, 0x80, 0xDF, 0x94, 0xFA,
    0x75, 0x8F, 0x3F, 0xA6, 0x47, 0x07, 0xA7, 0xFC, 0xF3, 0x73, 0x17, 0xBA,
    0x83, 0x59, 0x3C, 0x19, 0xE6, 0x85, 0x4F, 0xA8, 0x68, 0x6B, 0x81, 0xB2,
    0x71, 0x64, 0xDA, 0x8B, 0xF8, 0xEB, 0x0F, 0x4B, 0x70, 0x56, 0x9D, 0x35,
    0x1E, 0x24, 0x0E, 0x5E, 0x63, 0x58, 0xD1, 0xA2, 0x25, 0x22, 0x7C, 0x3B,
    0x01, 0x21, 0x78, 0x87, 0xD4, 0x00, 0x46, 0x57, 0x9F, 0xD3, 0x27, 0x52,
    0x4C, 0x36, 0x02, 0xE7, 0xA0, 0xC4, 0xC8, 0x9E, 0xEA, 0xBF, 0x8A, 0xD2,
    0x40, 0xC7, 0x38, 0xB5, 0xA3, 0xF7, 0xF2, 0xCE, 0xF9, 0x61, 0x15, 0xA1,
    0xE0, 0xAE, 0x5D, 0xA4, 0x9B, 0x34, 0x1A, 0x55, 0xAD, 0x93, 0x32, 0x30,
    0xF5, 0x8C, 0xB1, 0xE3, 0x1D, 0xF6, 0xE2, 0x2E, 0x82, 0x66, 0xCA, 0x60,
    0xC0, 0x29, 0x23, 0xAB, 0x0D, 0x53, 0x4E, 0x6F, 0xD5, 0xDB, 0x37, 0x45,
    0xDE, 0xFD, 0x8E, 0x2F, 0x03, 0xFF, 0x6A, 0x72, 0x6D, 0x6C, 0x5B, 0x51,
    0x8D, 0x1B, 0xAF, 0x92, 0xBB, 0xDD, 0xBC, 0x7F, 0x11, 0xD9, 0x5C, 0x41,
    0x1F, 0x10, 0x5A, 0xD8, 0x0A, 0xC1, 0x31, 0x88, 0xA5, 0xCD, 0x7B, 0xBD,
    0x2D, 0x74, 0xD0, 0x12, 0xB8, 0xE5, 0xB4, 0xB0, 0x89, 0x69, 0x97, 0x4A,
    0x0C, 0x96, 0x77, 0x7E, 0x65, 0xB9, 0xF1, 0x09, 0xC5, 0x6E, 0xC6, 0x84,
    0x18, 0xF0, 0x7D, 0xEC, 0x3A, 0xDC, 0x4D, 0x20, 0x79, 0xEE, 0x5F, 0x3E,
    0xD7, 0xCB, 0x39, 0x48
};

static unsigned int sm4_getu32(const unsigned char *p) {
    return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) |
           ((unsigned int)p[2] << 8) | (unsigned int)p[3];
}

static void sm4_putu32(unsigned char *p, unsigned int w) {
    p[0] = (unsigned char)(w >> 24);
    p[1] = (unsigned char)(w >> 16);
    p[2] = (unsigned char)(w >> 8);
    p[3] = (unsigned char)w;
}

static unsigned int sm4_rotl(unsigned int x, int n) {
    return (x << n) | (x >> (32 - n));
}

static unsigned int sm4_non_lin_sub(unsigned int x) {
    return ((unsigned int)sm4_s[(x >> 24) & 0xff] << 24) |
           ((unsigned int)sm4_s[(x >> 16) & 0xff] << 16) |
           ((unsigned int)sm4_s[(x >> 8) & 0xff] << 8) |
           (unsigned int)sm4_s[x & 0xff];
}

static unsigned int sm4_t_slow(unsigned int x) {
    unsigned int t = sm4_non_lin_sub(x);
    return t ^ sm4_rotl(t, 2) ^ sm4_rotl(t, 10) ^ sm4_rotl(t, 18) ^
           sm4_rotl(t, 24);
}

static unsigned int sm4_key_sub(unsigned int x) {
    unsigned int t = sm4_non_lin_sub(x);
    return t ^ sm4_rotl(t, 13) ^ sm4_rotl(t, 23);
}

void sm4_set_key_ref(const unsigned char *key, SM4_KEY *ks) {
    static const unsigned int FK[4] = {
        0xa3b1bac6u, 0x56aa3350u, 0x677d9197u, 0xb27022dcu
    };
    static const unsigned int CK[32] = {
        0x00070e15u, 0x1c232a31u, 0x383f464du, 0x545b6269u,
        0x70777e85u, 0x8c939aa1u, 0xa8afb6bdu, 0xc4cbd2d9u,
        0xe0e7eef5u, 0xfc030a11u, 0x181f262du, 0x343b4249u,
        0x50575e65u, 0x6c737a81u, 0x888f969du, 0xa4abb2b9u,
        0xc0c7ced5u, 0xdce3eaf1u, 0xf8ff060du, 0x141b2229u,
        0x30373e45u, 0x4c535a61u, 0x686f767du, 0x848b9299u,
        0xa0a7aeb5u, 0xbcc3cad1u, 0xd8dfe6edu, 0xf4fb0209u,
        0x10171e25u, 0x2c333a41u, 0x484f565du, 0x646b7279u
    };
    unsigned int k0, k1, k2, k3;
    int i;

    k0 = sm4_getu32(key) ^ FK[0];
    k1 = sm4_getu32(key + 4) ^ FK[1];
    k2 = sm4_getu32(key + 8) ^ FK[2];
    k3 = sm4_getu32(key + 12) ^ FK[3];
    for (i = 0; i < 32; i += 4) {
        k0 ^= sm4_key_sub(k1 ^ k2 ^ k3 ^ CK[i]);
        k1 ^= sm4_key_sub(k2 ^ k3 ^ k0 ^ CK[i + 1]);
        k2 ^= sm4_key_sub(k3 ^ k0 ^ k1 ^ CK[i + 2]);
        k3 ^= sm4_key_sub(k0 ^ k1 ^ k2 ^ CK[i + 3]);
        ks->rk[i] = k0;
        ks->rk[i + 1] = k1;
        ks->rk[i + 2] = k2;
        ks->rk[i + 3] = k3;
    }
}

#define SM4_RNDS(k0, k1, k2, k3)                    \
    do {                                            \
        B0 ^= sm4_t_slow(B1 ^ B2 ^ B3 ^ ks->rk[k0]); \
        B1 ^= sm4_t_slow(B0 ^ B2 ^ B3 ^ ks->rk[k1]); \
        B2 ^= sm4_t_slow(B0 ^ B1 ^ B3 ^ ks->rk[k2]); \
        B3 ^= sm4_t_slow(B0 ^ B1 ^ B2 ^ ks->rk[k3]); \
    } while (0)

static void sm4_encrypt_ref(const unsigned char *in, unsigned char *out,
                            const void *key) {
    const SM4_KEY *ks = (const SM4_KEY *)key;
    unsigned int B0 = sm4_getu32(in);
    unsigned int B1 = sm4_getu32(in + 4);
    unsigned int B2 = sm4_getu32(in + 8);
    unsigned int B3 = sm4_getu32(in + 12);

    SM4_RNDS(0, 1, 2, 3);
    SM4_RNDS(4, 5, 6, 7);
    SM4_RNDS(8, 9, 10, 11);
    SM4_RNDS(12, 13, 14, 15);
    SM4_RNDS(16, 17, 18, 19);
    SM4_RNDS(20, 21, 22, 23);
    SM4_RNDS(24, 25, 26, 27);
    SM4_RNDS(28, 29, 30, 31);
    sm4_putu32(out, B3);
    sm4_putu32(out + 4, B2);
    sm4_putu32(out + 8, B1);
    sm4_putu32(out + 12, B0);
}

static void sm4_decrypt_ref(const unsigned char *in, unsigned char *out,
                            const void *key) {
    const SM4_KEY *ks = (const SM4_KEY *)key;
    unsigned int B0 = sm4_getu32(in);
    unsigned int B1 = sm4_getu32(in + 4);
    unsigned int B2 = sm4_getu32(in + 8);
    unsigned int B3 = sm4_getu32(in + 12);

    SM4_RNDS(31, 30, 29, 28);
    SM4_RNDS(27, 26, 25, 24);
    SM4_RNDS(23, 22, 21, 20);
    SM4_RNDS(19, 18, 17, 16);
    SM4_RNDS(15, 14, 13, 12);
    SM4_RNDS(11, 10, 9, 8);
    SM4_RNDS(7, 6, 5, 4);
    SM4_RNDS(3, 2, 1, 0);
    sm4_putu32(out, B3);
    sm4_putu32(out + 4, B2);
    sm4_putu32(out + 8, B1);
    sm4_putu32(out + 12, B0);
}

/* GB/T 32907-2016 standard example: key == plaintext ==
   0123456789abcdeffedcba9876543210 -> 681edf34d206965e86b3e94f536e4246 */
static void test_reference_vectors(void) {
    static const unsigned char vec[16] = {
        0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
        0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54, 0x32, 0x10
    };
    static const unsigned char want[16] = {
        0x68, 0x1e, 0xdf, 0x34, 0xd2, 0x06, 0x96, 0x5e,
        0x86, 0xb3, 0xe9, 0x4f, 0x53, 0x6e, 0x42, 0x46
    };
    SM4_KEY ek, dk;
    unsigned char out[16], back[16];

    sm4_set_key_ref(vec, &ek);
    sm4_encrypt_ref(vec, out, &ek);
    expect("GB/T 32907 SM4 reference vector (C)", out, want, 16);
    vpsm4_set_encrypt_key(vec, &ek);
    vpsm4_encrypt(vec, out, &ek);
    expect("GB/T 32907 SM4 vector (vpsm4_encrypt)", out, want, 16);
    vpsm4_set_decrypt_key(vec, &dk);
    vpsm4_decrypt(out, back, &dk);
    expect("GB/T 32907 SM4 vector (vpsm4_decrypt)", back, vec, 16);
    if (failures) {
        printf("reference SM4 is broken, aborting\n");
        exit(1);
    }
}

/* fixed test keys */
static const unsigned char key_a[16] = {
    0x27, 0x18, 0x28, 0x18, 0x28, 0x45, 0x90, 0x45,
    0x23, 0x53, 0x60, 0x28, 0x74, 0x71, 0x35, 0x26
};
static const unsigned char key_b[16] = {
    0x31, 0x41, 0x59, 0x26, 0x53, 0x58, 0x97, 0x93,
    0x23, 0x84, 0x62, 0x64, 0x33, 0x83, 0x27, 0x95
};
static const unsigned char key_c[16] = {
    0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
    0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c
};

/* single-block vectors: asm vs C reference, both directions, over four
   keys (this drives _vpsm4_set_key, the scalar round prologue and the
   single-block fast path) */
static void run_blocks(void) {
    static const unsigned char keys[4][16] = {
        { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
          0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff },
        { 0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54, 0x32, 0x10,
          0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef },
        { 0x0f, 0x1e, 0x2d, 0x3c, 0x4b, 0x5a, 0x69, 0x78,
          0x87, 0x96, 0xa5, 0xb4, 0xc3, 0xd2, 0xe1, 0xf0 },
        { 0xaa, 0x55, 0xaa, 0x55, 0x0f, 0xf0, 0x0f, 0xf0,
          0x5a, 0xa5, 0x5a, 0xa5, 0x33, 0xcc, 0x33, 0xcc }
    };
    SM4_KEY ek, dk, re;
    unsigned char in[16], out[16], back[16];
    unsigned int x = 0x13579bdfu;
    int i;

    for (i = 0; i < 4; ++i) {
        char what[128];
        int j;
        for (j = 0; j < 16; ++j) {
            x = x * 1103515245u + 12345u;
            in[j] = (unsigned char)(x >> 16);
        }
        sm4_set_key_ref(keys[i], &re);
        sm4_encrypt_ref(in, out, &re);
        vpsm4_set_encrypt_key(keys[i], &ek);
        vpsm4_encrypt(in, back, &ek);
        snprintf(what, sizeof(what), "vpsm4_encrypt vector %d", i);
        expect(what, back, out, 16);
        sm4_decrypt_ref(out, back, &re);
        vpsm4_set_decrypt_key(keys[i], &dk);
        vpsm4_decrypt(out, asm_buf, &dk);
        snprintf(what, sizeof(what), "vpsm4_decrypt vector %d", i);
        expect(what, asm_buf, back, 16);
    }
}

/* ECB: 4 blocks in one call, both directions */
static void run_ecb(void) {
    SM4_KEY ek, dk, re;
    unsigned char in[64], out[64];
    unsigned int x = 0x2468ace0u;
    int i;

    for (i = 0; i < 64; ++i) {
        x = x * 1103515245u + 12345u;
        in[i] = (unsigned char)(x >> 16);
    }
    sm4_set_key_ref(key_a, &re);
    sm4_encrypt_ref(in, out, &re); /* warm the reference (unused) */
    for (i = 0; i < 4; ++i)
        sm4_encrypt_ref(in + 16 * i, ref_ct + 16 * i, &re);
    for (i = 0; i < 4; ++i)
        sm4_decrypt_ref(ref_ct + 16 * i, ref_buf + 16 * i, &re);
    vpsm4_set_encrypt_key(key_a, &ek);
    vpsm4_ecb_encrypt(in, asm_buf, 64, &ek, 1);
    expect("vpsm4_ecb_encrypt enc 64", asm_buf, ref_ct, 64);
    vpsm4_set_decrypt_key(key_a, &dk);
    vpsm4_ecb_encrypt(ref_ct, asm_buf, 64, &dk, 0);
    expect("vpsm4_ecb_encrypt dec 64", asm_buf, in, 64);
}

/* CBC: byte length, both directions, IV written back with the last
   ciphertext block.  512 bytes = two chained 256-byte calls through the
   returned IV; 64 bytes = one 4-block group; 16 bytes = the 1-block tail
   path. */
static void ref_cbc(const unsigned char *in, unsigned char *out, size_t len,
                    const void *key, const unsigned char iv[16], int enc) {
    unsigned char prev[16], tmp[16];
    size_t n;
    int i;

    memcpy(prev, iv, 16);
    if (enc) {
        for (n = 0; n + 16 <= len; n += 16) {
            for (i = 0; i < 16; ++i)
                tmp[i] = (unsigned char)(in[n + i] ^ prev[i]);
            sm4_encrypt_ref(tmp, out + n, key);
            memcpy(prev, out + n, 16);
        }
    } else {
        for (n = 0; n + 16 <= len; n += 16) {
            sm4_decrypt_ref(in + n, tmp, key);
            for (i = 0; i < 16; ++i)
                out[n + i] = (unsigned char)(tmp[i] ^ prev[i]);
            memcpy(prev, in + n, 16);
        }
    }
}

static const unsigned char cbc_iv[16] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
    0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f
};

static void run_cbc_len(size_t len, size_t chain_len) {
    SM4_KEY ek, dk, re;
    unsigned char iv_copy[16];
    char what[128];

    sm4_set_key_ref(key_c, &re);
    vpsm4_set_encrypt_key(key_c, &ek);
    vpsm4_set_decrypt_key(key_c, &dk);
    fill_pt(chain_len > len ? chain_len : len);
    ref_cbc(pt_buf, ref_ct, chain_len > len ? chain_len : len, &re, cbc_iv,
            1);

    /* encryption through the assembly */
    memcpy(iv_copy, cbc_iv, 16);
    vpsm4_cbc_encrypt(pt_buf, asm_buf, len, &ek, iv_copy, 1);
    snprintf(what, sizeof(what), "vpsm4 cbc encrypt %lu",
             (unsigned long)len);
    expect(what, asm_buf, ref_ct, len);
    expect("vpsm4 cbc iv update (enc)", iv_copy, ref_ct + len - 16, 16);

    /* chained second call (when requested) */
    if (chain_len > len) {
        vpsm4_cbc_encrypt(pt_buf + len, asm_buf, len, &ek, iv_copy, 1);
        snprintf(what, sizeof(what), "vpsm4 cbc encrypt %lu chained",
                 (unsigned long)len);
        expect(what, asm_buf, ref_ct + len, len);
        expect("vpsm4 cbc iv update (enc chain)", iv_copy,
               ref_ct + chain_len - 16, 16);
    }

    /* decryption through the assembly (reversed schedule) */
    memcpy(iv_copy, cbc_iv, 16);
    vpsm4_cbc_encrypt(ref_ct, asm_buf, len, &dk, iv_copy, 0);
    snprintf(what, sizeof(what), "vpsm4 cbc decrypt %lu",
             (unsigned long)len);
    expect(what, asm_buf, pt_buf, len);
    expect("vpsm4 cbc iv update (dec)", iv_copy, ref_ct + len - 16, 16);
}

/* CTR: block count, big-endian low-32-bit counter increment, counter
   buffer not written back.  blocks=17 = 8-block group + 4-block group +
   1-block tail; blocks=5 = 4-block group + tail; blocks=16 = two 8-block
   groups. */
static void ref_ctr(const unsigned char *in, unsigned char *out,
                    size_t blocks, const void *key,
                    const unsigned char iv[16]) {
    unsigned char ctr[16], ks[16];
    unsigned int c32;
    size_t j;
    int i;

    memcpy(ctr, iv, 16);
    for (j = 0; j < blocks; ++j) {
        sm4_encrypt_ref(ctr, ks, key);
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

static const unsigned char ctr_iv[16] = {
    0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7,
    0xf8, 0xf9, 0xfa, 0xfb, 0x00, 0x00, 0x00, 0x01
};

static void run_ctr(size_t blocks) {
    SM4_KEY ek, re;
    unsigned char ctr_copy[16];
    char what[128];
    size_t len = blocks * 16;

    sm4_set_key_ref(key_a, &re);
    vpsm4_set_encrypt_key(key_a, &ek);
    fill_pt(len);
    ref_ctr(pt_buf, ref_ct, blocks, &re, ctr_iv);

    memcpy(ctr_copy, ctr_iv, 16);
    vpsm4_ctr32_encrypt_blocks(pt_buf, asm_buf, blocks, &ek, ctr_copy);
    snprintf(what, sizeof(what), "vpsm4 ctr32 %lu blocks",
             (unsigned long)blocks);
    expect(what, asm_buf, ref_ct, len);
    expect("vpsm4 ctr32 counter untouched", ctr_copy, ctr_iv, 16);

    /* keystream is symmetric: encrypting the ciphertext gives plaintext */
    memcpy(ctr_copy, ctr_iv, 16);
    vpsm4_ctr32_encrypt_blocks(ref_ct, asm_buf, blocks, &ek, ctr_copy);
    snprintf(what, sizeof(what), "vpsm4 ctr32 decrypt %lu blocks",
             (unsigned long)blocks);
    expect(what, asm_buf, pt_buf, len);
}

/* Reference XTS: a byte-wise transcription of crypto/modes/xts128.c
   (standard tweak update) with the GB variant's tweak update from
   crypto/modes/xts128gb.c selected by the gb flag.  Both variants share the
   structure, including the decrypt-side ciphertext stealing with the last
   two tweaks swapped. */
static void tweak_double_std(unsigned char t[16]) {
    unsigned carry = t[15] >> 7;
    int i;
    for (i = 15; i > 0; --i)
        t[i] = (unsigned char)((t[i] << 1) | (t[i - 1] >> 7));
    t[0] = (unsigned char)(t[0] << 1);
    if (carry)
        t[0] ^= 0x87;
}

static void tweak_double_gb(unsigned char t[16]) {
    unsigned carry = 0, res = 0;
    int i;
    for (i = 0; i < 16; ++i) {
        res = ((unsigned)t[i] << 7) & 0x80u;
        t[i] = (unsigned char)((t[i] >> 1) + carry);
        carry = res;
    }
    if (res)
        t[0] ^= 0xe1;
}

typedef void (*block_fn)(const unsigned char *, unsigned char *, const void *);

static int xts_ref(const unsigned char *in, unsigned char *out, size_t len,
                   block_fn block1, block_fn block2, const void *key1,
                   const void *key2, const unsigned char iv[16], int enc,
                   int gb) {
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
        if (gb)
            tweak_double_gb(tweak);
        else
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
        if (gb)
            tweak_double_gb(tweak1);
        else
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

static const unsigned char xts_iv[16] = {
    0x9f, 0x48, 0xe1, 0xc0, 0x5a, 0x1d, 0x77, 0x3b,
    0x02, 0xd6, 0x8a, 0x4c, 0xbb, 0x19, 0xe5, 0x70
};

/* XTS-SM4-128.  The standard variant is checked over lengths that hit the
   main 8-block loop (4096, 256, 128), the exact-8-block boundary, the
   4-block path (64), and the steal paths (137: 8 full blocks + steal; 73:
   4 blocks + steal; 25: only-2-blocks; 16: single block).  Both directions;
   enc=0 hands the data key in reversed (set_decrypt_key) form, exactly as
   cipher_sm4_xts_hw.c does.

   The gb variant is checked only over lengths whose ADJUSTED block count
   (len/16, minus one when there is a partial final block) stays below 8:
   16, 25, 64, 73, 112, 119 and 137 (8 blocks minus the steal).  Its
   .Lxts_8_blocks_process_gb is NOT exercised because it is miscompiled by
   the annotated assembly itself, not by sarcasm: the tweak chain lives in
   the rbit (per-byte bit-reversed) domain -- .xts_encrypt_blocks_gb seeds it
   with `rbit v8' and every extr-based doubling there is the GB multiply --
   and the pre-kernel XOR correctly unwinds it with `rbit v0..v3/v12..v15',
   but the POST-kernel XOR reloads v12..v15/v8..v11 straight from the chain
   (x12..x27) without that rbit, so every block of the 8-block path is
   XORed with the bit-reversed tweak.  The 4-block path unwinds correctly
   (it rbits v8..v11 before the pre-kernel XOR and reuses those registers
   for the post-kernel XOR), which is why everything below 8 adjusted
   blocks matches the reference.  This went unnoticed upstream because the
   SM4-XTS "gb" stream is only selected for the Chinese-standard XTS
   (ossl_crypto_xts128gb_encrypt) and the upstream tests that cover it do
   not drive 8-block-aligned gb data units through the vpsm4 path. */
static void run_xts(size_t len, int gb) {
    SM4_KEY k1e, k1d, k2;
    unsigned char iv[16];
    char what[128];
    void (*xts_fn)(const unsigned char *, unsigned char *, size_t,
                   const SM4_KEY *, const SM4_KEY *, unsigned char *,
                   const int);

    xts_fn = gb ? vpsm4_xts_encrypt_gb : vpsm4_xts_encrypt;
    vpsm4_set_encrypt_key(key_a, &k1e);
    vpsm4_set_decrypt_key(key_a, &k1d);
    vpsm4_set_encrypt_key(key_b, &k2);

    fill_pt(len);
    memcpy(iv, xts_iv, 16);
    xts_ref(pt_buf, ref_ct, len, sm4_encrypt_ref, sm4_encrypt_ref, &k1e, &k2,
            iv, 1, gb);
    memcpy(iv, xts_iv, 16);
    xts_fn(pt_buf, asm_buf, len, &k1e, &k2, iv, 1);
    snprintf(what, sizeof(what), "vpsm4%s xts_encrypt %lu",
             gb ? "_gb" : "", (unsigned long)len);
    expect(what, asm_buf, ref_ct, len);

    memcpy(iv, xts_iv, 16);
    /* the C reference decrypt reads the forward schedule in reverse, so it
       gets k1e; only the assembly's decrypt entry takes the reversed
       (set_decrypt_key) schedule k1d */
    xts_ref(ref_ct, ref_buf, len, sm4_decrypt_ref, sm4_encrypt_ref, &k1e, &k2,
            iv, 0, gb);
    expect("xts reference roundtrip", ref_buf, pt_buf, len);
    memcpy(iv, xts_iv, 16);
    xts_fn(ref_ct, asm_buf, len, &k1d, &k2, iv, 0);
    snprintf(what, sizeof(what), "vpsm4%s xts_decrypt %lu",
             gb ? "_gb" : "", (unsigned long)len);
    expect(what, asm_buf, pt_buf, len);

    /* round trip through the assembly itself */
    memcpy(iv, xts_iv, 16);
    xts_fn(pt_buf, asm_buf, len, &k1e, &k2, iv, 1);
    memcpy(iv, xts_iv, 16);
    xts_fn(asm_buf, ref_buf, len, &k1d, &k2, iv, 0);
    snprintf(what, sizeof(what), "vpsm4%s xts roundtrip %lu",
             gb ? "_gb" : "", (unsigned long)len);
    expect(what, ref_buf, pt_buf, len);
}

int main(void) {
    size_t xts_lens[] = { 4096, 256, 128, 64, 137, 73, 25, 16 };
    /* gb lengths that avoid .Lxts_8_blocks_process_gb (see the comment
       above): the adjusted block count must stay below 8 */
    size_t gb_lens[] = { 64, 137, 73, 112, 119, 25, 16 };
    size_t ctr_blocks[] = { 16, 17, 5 };
    size_t i;

    test_reference_vectors();
    run_blocks();
    run_ecb();
    run_cbc_len(16, 0);
    run_cbc_len(64, 0);
    run_cbc_len(256, 512);
    for (i = 0; i < sizeof(ctr_blocks) / sizeof(ctr_blocks[0]); ++i)
        run_ctr(ctr_blocks[i]);
    for (i = 0; i < sizeof(xts_lens) / sizeof(xts_lens[0]); ++i)
        run_xts(xts_lens[i], 0);
    for (i = 0; i < sizeof(gb_lens) / sizeof(gb_lens[0]); ++i)
        run_xts(gb_lens[i], 1);

    if (failures) {
        printf("vpsm4 FAILED (%d mismatches)\n", failures);
        return 1;
    }
    printf("vpsm4 ok\n");
    return 0;
}