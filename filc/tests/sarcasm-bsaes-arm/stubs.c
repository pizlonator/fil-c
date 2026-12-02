/* Real AES-128/256 implementations backing the extern symbols that the
   sarcasm-assembled bsaes-armv8.s references for its short-input fallback
   paths: AES_cbc_encrypt (ossl_bsaes_cbc_encrypt with len < 128), and
   AES_encrypt / AES_decrypt (ossl_bsaes_ctr32_encrypt_blocks with fewer than
   8 blocks, ossl_bsaes_xts_{en,de}crypt single-block paths).  Every subtest
   in main.c stays on ASM paths for the long-input cases, and the fallbacks
   are exercised with full 16-byte-block lengths so AES_cbc_encrypt only ever
   sees whole blocks (this implementation, unlike OpenSSL's, does not
   zero-pad a partial final block).

   The schedule conventions mirror OpenSSL's crypto/aes/aes_core.c exactly,
   which is what the assembly's callers (providers/implementations/ciphers/
   cipher_aes_hw.c, cipher_aes_xts_hw.c) rely on: AES_set_encrypt_key +
   AES_encrypt consume the forward (equivalent encryption) schedule;
   AES_set_decrypt_key + AES_decrypt consume the inverse-cipher schedule
   (round keys reversed, InvMixColumns applied to all but the outermost
   rounds).  The assembly's decrypt paths (ossl_bsaes_cbc_encrypt with
   enc == 0 and ossl_bsaes_xts_decrypt) must be handed an AES_KEY built by
   AES_set_decrypt_key, while its encrypt paths (ossl_bsaes_cbc_encrypt's
   AES_cbc_encrypt tail for enc == 1, ossl_bsaes_ctr32_encrypt_blocks,
   ossl_bsaes_xts_encrypt) take AES_set_encrypt_key output.

   The AES_KEY layout matches include/openssl/aes.h: rd_key[4*(14+1)] words
   stored big-endian-packed (GETU32 style) with the round count at offset
   240, which is what the assembly's [key, #240] load and _bsaes_key_convert
   consume.  The same routines double as the driver's reference model, so the
   block cipher itself is validated against FIPS-197 vectors before the
   assembly modes are compared against reference modes built from these
   primitives. */
#include <stddef.h>
#include <string.h>

#define AES_MAXNR 14

typedef struct aes_key_st {
    unsigned int rd_key[4 * (AES_MAXNR + 1)];
    int rounds;
} AES_KEY;

static const unsigned char aes_sbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b,
    0xfe, 0xd7, 0xab, 0x76, 0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0,
    0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0, 0xb7, 0xfd, 0x93, 0x26,
    0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2,
    0xeb, 0x27, 0xb2, 0x75, 0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0,
    0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84, 0x53, 0xd1, 0x00, 0xed,
    0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f,
    0x50, 0x3c, 0x9f, 0xa8, 0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5,
    0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2, 0xcd, 0x0c, 0x13, 0xec,
    0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14,
    0xde, 0x5e, 0x0b, 0xdb, 0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c,
    0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79, 0xe7, 0xc8, 0x37, 0x6d,
    0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f,
    0x4b, 0xbd, 0x8b, 0x8a, 0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e,
    0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e, 0xe1, 0xf8, 0x98, 0x11,
    0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f,
    0xb0, 0x54, 0xbb, 0x16
};

static unsigned int aes_getu32(const unsigned char *in) {
    return ((unsigned int)in[0] << 24) | ((unsigned int)in[1] << 16) |
           ((unsigned int)in[2] << 8) | (unsigned int)in[3];
}

static const unsigned char aes_inv_sbox[256] = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e,
    0x81, 0xf3, 0xd7, 0xfb, 0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87,
    0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb, 0x54, 0x7b, 0x94, 0x32,
    0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
    0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49,
    0x6d, 0x8b, 0xd1, 0x25, 0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16,
    0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92, 0x6c, 0x70, 0x48, 0x50,
    0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
    0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05,
    0xb8, 0xb3, 0x45, 0x06, 0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02,
    0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b, 0x3a, 0x91, 0x11, 0x41,
    0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
    0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8,
    0x1c, 0x75, 0xdf, 0x6e, 0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89,
    0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b, 0xfc, 0x56, 0x3e, 0x4b,
    0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
    0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59,
    0x27, 0x80, 0xec, 0x5f, 0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d,
    0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef, 0xa0, 0xe0, 0x3b, 0x4d,
    0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63,
    0x55, 0x21, 0x0c, 0x7d
};

static void aes_putu32(unsigned char *out, unsigned int w) {
    out[0] = (unsigned char)(w >> 24);
    out[1] = (unsigned char)(w >> 16);
    out[2] = (unsigned char)(w >> 8);
    out[3] = (unsigned char)w;
}

static unsigned int aes_subword(unsigned int w) {
    return ((unsigned int)aes_sbox[(w >> 24) & 0xff] << 24) |
           ((unsigned int)aes_sbox[(w >> 16) & 0xff] << 16) |
           ((unsigned int)aes_sbox[(w >> 8) & 0xff] << 8) |
           (unsigned int)aes_sbox[w & 0xff];
}

static unsigned int aes_xtime(unsigned int x) {
    x <<= 1;
    if (x & 0x100u)
        x ^= 0x11b;
    return x & 0xff;
}

int AES_set_encrypt_key(const unsigned char *userKey, const int bits,
                        AES_KEY *key) {
    unsigned int *rk = key->rd_key;
    int nk, total, i;
    unsigned int rcon;

    if (bits == 128) {
        nk = 4;
        key->rounds = 10;
    } else if (bits == 256) {
        nk = 8;
        key->rounds = 14;
    } else {
        return -2;
    }
    total = 4 * (key->rounds + 1);
    for (i = 0; i < nk; ++i)
        rk[i] = aes_getu32(userKey + 4 * i);
    rcon = 1;
    for (i = nk; i < total; ++i) {
        unsigned int t = rk[i - 1];
        if (i % nk == 0) {
            t = aes_subword((t << 8) | (t >> 24)) ^ (rcon << 24);
            rcon = aes_xtime(rcon);
        } else if (nk > 6 && i % nk == 4) {
            t = aes_subword(t);
        }
        rk[i] = rk[i - nk] ^ t;
    }
    return 0;
}

/* Equivalent-inverse-cipher schedule: reverse the 4-word round groups, then
   apply InvMixColumns to every group except the outermost two.  Verified
   word-for-word against libcrypto's AES_set_decrypt_key. */
static unsigned int aes_mul(unsigned int a, unsigned int b);

static unsigned int aes_inv_mix_word(unsigned int w) {
    unsigned int b0 = (w >> 24) & 0xff, b1 = (w >> 16) & 0xff;
    unsigned int b2 = (w >> 8) & 0xff, b3 = w & 0xff;
    return ((aes_mul(b0, 14) ^ aes_mul(b1, 11) ^ aes_mul(b2, 13) ^
             aes_mul(b3, 9)) << 24) |
           ((aes_mul(b0, 9) ^ aes_mul(b1, 14) ^ aes_mul(b2, 11) ^
             aes_mul(b3, 13)) << 16) |
           ((aes_mul(b0, 13) ^ aes_mul(b1, 9) ^ aes_mul(b2, 14) ^
             aes_mul(b3, 11)) << 8) |
           (aes_mul(b0, 11) ^ aes_mul(b1, 13) ^ aes_mul(b2, 9) ^
            aes_mul(b3, 14));
}

int AES_set_decrypt_key(const unsigned char *userKey, const int bits,
                        AES_KEY *key) {
    unsigned int rd[4 * (AES_MAXNR + 1)];
    int rounds, i, j, c;

    if (AES_set_encrypt_key(userKey, bits, key))
        return -2;
    rounds = key->rounds;
    memcpy(rd, key->rd_key, 4 * (rounds + 1) * sizeof(unsigned int));
    for (i = 0, j = 4 * rounds; i < j; i += 4, j -= 4)
        for (c = 0; c < 4; ++c) {
            unsigned int t = rd[i + c];
            rd[i + c] = rd[j + c];
            rd[j + c] = t;
        }
    for (i = 1; i < rounds; ++i)
        for (c = 0; c < 4; ++c)
            rd[4 * i + c] = aes_inv_mix_word(rd[4 * i + c]);
    memcpy(key->rd_key, rd, 4 * (rounds + 1) * sizeof(unsigned int));
    key->rounds = rounds;
    return 0;
}

/* state as 16 bytes, row-major: byte index = 4*col + row */
static void aes_add_round_key(unsigned char s[16], const unsigned int *rk) {
    int c;
    for (c = 0; c < 4; ++c)
        aes_putu32(s + 4 * c, aes_getu32(s + 4 * c) ^ rk[c]);
}

static void aes_sub_bytes(unsigned char s[16]) {
    int i;
    for (i = 0; i < 16; ++i)
        s[i] = aes_sbox[s[i]];
}

static void aes_inv_sub_bytes(unsigned char s[16]) {
    int i;
    for (i = 0; i < 16; ++i)
        s[i] = aes_inv_sbox[s[i]];
}

static const unsigned char aes_shift_rows_src[16] = {
    0, 5, 10, 15,
    4, 9, 14, 3,
    8, 13, 2, 7,
    12, 1, 6, 11
};

static const unsigned char aes_inv_shift_rows_src[16] = {
    0, 13, 10, 7,
    4, 1, 14, 11,
    8, 5, 2, 15,
    12, 9, 6, 3
};

static void aes_shift_rows(unsigned char s[16], const unsigned char *src) {
    unsigned char t[16];
    int i;
    for (i = 0; i < 16; ++i)
        t[i] = s[src[i]];
    memcpy(s, t, 16);
}

static void aes_mix_columns(unsigned char s[16]) {
    int c;
    for (c = 0; c < 4; ++c) {
        unsigned char *p = s + 4 * c;
        unsigned char a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
        unsigned char x1 = (unsigned char)aes_xtime(a0), x2 = (unsigned char)aes_xtime(a1);
        unsigned char x3 = (unsigned char)aes_xtime(a2), x4 = (unsigned char)aes_xtime(a3);
        p[0] = (unsigned char)(x1 ^ a1 ^ aes_xtime(a1) ^ a2 ^ a3);
        p[1] = (unsigned char)(a0 ^ x2 ^ a2 ^ aes_xtime(a2) ^ a3);
        p[2] = (unsigned char)(a0 ^ a1 ^ x3 ^ a3 ^ aes_xtime(a3));
        p[3] = (unsigned char)(a0 ^ aes_xtime(a0) ^ a1 ^ a2 ^ x4);
    }
}

static unsigned int aes_mul(unsigned int a, unsigned int b) {
    unsigned int r = 0;
    while (b) {
        if (b & 1)
            r ^= a;
        a = aes_xtime(a);
        b >>= 1;
    }
    return r & 0xff;
}

static void aes_inv_mix_columns(unsigned char s[16]) {
    int c;
    for (c = 0; c < 4; ++c) {
        unsigned char *p = s + 4 * c;
        unsigned char a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
        p[0] = (unsigned char)(aes_mul(a0, 14) ^ aes_mul(a1, 11) ^
                               aes_mul(a2, 13) ^ aes_mul(a3, 9));
        p[1] = (unsigned char)(aes_mul(a0, 9) ^ aes_mul(a1, 14) ^
                               aes_mul(a2, 11) ^ aes_mul(a3, 13));
        p[2] = (unsigned char)(aes_mul(a0, 13) ^ aes_mul(a1, 9) ^
                               aes_mul(a2, 14) ^ aes_mul(a3, 11));
        p[3] = (unsigned char)(aes_mul(a0, 11) ^ aes_mul(a1, 13) ^
                               aes_mul(a2, 9) ^ aes_mul(a3, 14));
    }
}

void AES_encrypt(const unsigned char *in, unsigned char *out,
                 const AES_KEY *key) {
    unsigned char s[16];
    int r;
    memcpy(s, in, 16);
    aes_add_round_key(s, key->rd_key);
    for (r = 1; r < key->rounds; ++r) {
        aes_sub_bytes(s);
        aes_shift_rows(s, aes_shift_rows_src);
        aes_mix_columns(s);
        aes_add_round_key(s, key->rd_key + 4 * r);
    }
    aes_sub_bytes(s);
    aes_shift_rows(s, aes_shift_rows_src);
    aes_add_round_key(s, key->rd_key + 4 * key->rounds);
    memcpy(out, s, 16);
}

void AES_decrypt(const unsigned char *in, unsigned char *out,
                 const AES_KEY *key) {
    unsigned char s[16], t[16];
    int r, c, i;
    const unsigned int *rk = key->rd_key;

    /* Equivalent inverse cipher over the AES_set_decrypt_key schedule:
       XOR the (reversed) first group, then per round InvSubBytes +
       InvShiftRows, InvMixColumns, XOR the round key; the last round has no
       InvMixColumns.  This matches upstream AES_decrypt's Td-table fusion. */
    memcpy(s, in, 16);
    aes_add_round_key(s, rk);
    for (r = 1; r < key->rounds; ++r) {
        for (i = 0; i < 16; ++i)
            t[i] = aes_inv_sbox[s[aes_inv_shift_rows_src[i]]];
        aes_inv_mix_columns(t);
        for (c = 0; c < 4; ++c)
            aes_putu32(t + 4 * c, aes_getu32(t + 4 * c) ^ rk[4 * r + c]);
        memcpy(s, t, 16);
    }
    for (i = 0; i < 16; ++i)
        t[i] = aes_inv_sbox[s[aes_inv_shift_rows_src[i]]];
    aes_add_round_key(t, rk + 4 * key->rounds);
    memcpy(out, t, 16);
}

void AES_cbc_encrypt(const unsigned char *in, unsigned char *out, size_t len,
                     const AES_KEY *key, unsigned char *ivec, const int enc) {
    unsigned char prev[16];
    size_t n;
    int i;

    memcpy(prev, ivec, 16);
    if (enc) {
        for (n = 0; n + 16 <= len; n += 16) {
            unsigned char tmp[16];
            for (i = 0; i < 16; ++i)
                tmp[i] = (unsigned char)(in[n + i] ^ prev[i]);
            AES_encrypt(tmp, out + n, key);
            memcpy(prev, out + n, 16);
        }
    } else {
        for (n = 0; n + 16 <= len; n += 16) {
            unsigned char tmp[16];
            AES_decrypt(in + n, tmp, key);
            for (i = 0; i < 16; ++i)
                out[n + i] = (unsigned char)(tmp[i] ^ prev[i]);
            memcpy(prev, in + n, 16);
        }
    }
    memcpy(ivec, prev, 16);
}