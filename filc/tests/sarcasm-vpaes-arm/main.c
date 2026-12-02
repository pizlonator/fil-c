/* vpaes-armv8 through sarcasm: the AES scalar kernels, the key schedule, and
   the CBC dispatcher's decrypt delegation. The dispatcher's upstream tail
   branch (b.eq vpaes_cbc_decrypt) is a cross-function branch the sarcasm arm64
   cannot model; the patched perlasm inverts it into a full-CC CALL of
   vpaes_cbc_decrypt followed by the dispatcher's own return. The CBC-decrypt
   runs below exercise that delegation with the SP 800-38A vectors; the
   scalar/ECB runs are the FIPS-197 known answers. */
#include <stdio.h>
#include <string.h>

typedef struct { unsigned char rd_key[240]; int rounds; } AES_KEY;
extern void vpaes_set_encrypt_key(const unsigned char *key, int bits, AES_KEY *k);
extern void vpaes_set_decrypt_key(const unsigned char *key, int bits, AES_KEY *k);
extern void vpaes_encrypt(const unsigned char *in, unsigned char *out, const AES_KEY *k);
extern void vpaes_decrypt(const unsigned char *in, unsigned char *out, const AES_KEY *k);
extern void vpaes_cbc_encrypt(const unsigned char *in, unsigned char *out, size_t len,
                              const AES_KEY *key, unsigned char *ivec, int enc);

static void hex(const char *h, unsigned char *p, int n) {
    int i;
    for (i = 0; i < n; i++) {
        int hi = h[2*i], lo = h[2*i+1];
        hi = (hi >= '0' && hi <= '9') ? hi - '0' : (hi >= 'a' && hi <= 'f') ? hi - 'a' + 10 : hi - 'A' + 10;
        lo = (lo >= '0' && lo <= '9') ? lo - '0' : (lo >= 'a' && lo <= 'f') ? lo - 'a' + 10 : lo - 'A' + 10;
        p[i] = (unsigned char)(hi * 16 + lo);
    }
}
static int cmp(const char *what, const unsigned char *got, const char *want, int n) {
    unsigned char w[64];
    unsigned char g[64];
    hex(want, w, n);
    memcpy(g, got, n);
    if (memcmp(g, w, n)) {
        printf("%s MISMATCH\n  got:", what);
        for (int i = 0; i < n; i++) printf(" %02x", g[i]);
        printf("\n");
        return 0;
    }
    return 1;
}

static unsigned char exp128cbc[64];

int main(void) {
    unsigned char key[32], iv[16], in[64], out[64], rt[64], iv2[16];
    AES_KEY ek, dk;

    /* FIPS-197 C.1 AES-128 */
    hex("000102030405060708090a0b0c0d0e0f", key, 16);
    hex("00112233445566778899aabbccddeeff", in, 16);
    vpaes_set_encrypt_key(key, 128, &ek);
    vpaes_encrypt(in, out, &ek);
    if (!cmp("aes128 enc", out, "69c4e0d86a7b0430d8cdb78070b4c55a", 16)) return 1;
    vpaes_set_decrypt_key(key, 128, &dk);
    vpaes_decrypt(out, rt, &dk);
    if (memcmp(rt, in, 16)) { printf("aes128 dec MISMATCH\n"); return 1; }

    /* FIPS-197 C.3 AES-256 */
    hex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", key, 32);
    vpaes_set_encrypt_key(key, 256, &ek);
    vpaes_encrypt(in, out, &ek);
    if (!cmp("aes256 enc", out, "8ea2b7ca516745bfeafc49904b496089", 16)) return 1;
    vpaes_set_decrypt_key(key, 256, &dk);
    vpaes_decrypt(out, rt, &dk);
    if (memcmp(rt, in, 16)) { printf("aes256 dec MISMATCH\n"); return 1; }

    /* SP 800-38A F.2.1 CBC-AES128.Encrypt (verified against an independent
       AES implementation), then the F.2.1 decrypt - which takes the
       dispatcher's delegated vpaes_cbc_decrypt call. */
    hex("2b7e151628aed2a6abf7158809cf4f3c", key, 16);
    hex("000102030405060708090a0b0c0d0e0f", iv, 16);
    hex("6bc1bee22e409f96e93d7e117393172a"
        "ae2d8a571e03ac9c9eb76fac45af8e51"
        "30c81c46a35ce411e5fbc1191a0a52ef"
        "f69f2445df4f9b17ad2b417be66c3710", in, 64);
    hex("7649abac8119b246cee98e9b12e9197d5086cb9b507219ee95db113a9176"
        "78b273bed6b8e3c1743b7116e69e222295163ff1caa1681fac09120eca30"
        "7586e1a7", exp128cbc, 64);
    vpaes_set_encrypt_key(key, 128, &ek);
    vpaes_set_decrypt_key(key, 128, &dk);
    memcpy(iv2, iv, 16);
    vpaes_cbc_encrypt(in, out, 64, &ek, iv2, 1);
    if (!cmp("cbc128 enc", out, "7649abac8119b246cee98e9b12e9197d5086cb9b507219ee95db113a9176"
        "78b273bed6b8e3c1743b7116e69e222295163ff1caa1681fac09120eca30"
        "7586e1a7", 64)) return 1;
    memcpy(iv2, iv, 16);
    vpaes_cbc_encrypt(out, rt, 64, &dk, iv2, 0);
    if (memcmp(rt, in, 64)) { printf("cbc128 dec MISMATCH\n"); return 1; }

    /* SP 800-38A F.2.5 CBC-AES256.Decrypt (ciphertext cross-checked with an
       independent implementation). enc=0 -> the delegated vpaes_cbc_decrypt
       body again. */
    hex("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4", key, 32);
    hex("f58c4c04d6e5f1ba779eabfb5f7bfbd6"
        "9cfc4e967edb808d679f777bc6702c7d"
        "39f23369a9d9bacfa530e26304231461"
        "b2eb05e2c39be9fcda6c19078c6a9d1b", in, 64);
    vpaes_set_decrypt_key(key, 256, &dk);
    vpaes_set_encrypt_key(key, 256, &ek);
    memcpy(iv2, iv, 16);
    vpaes_cbc_encrypt(in, out, 64, &dk, iv2, 0);
    if (!cmp("cbc256 dec", out, "6bc1bee22e409f96e93d7e117393172a", 16)) return 1;
    memcpy(iv2, iv, 16);
    vpaes_cbc_encrypt(out, rt, 64, &ek, iv2, 1);
    if (memcmp(rt, in, 64)) { printf("cbc256 enc MISMATCH\n"); return 1; }

    printf("vpaes ok\n");
    return 0;
}
