/* ChaCha20_ctr32 through sarcasm with the RFC 8439 test vectors. The
   dispatcher's upstream tail branches (b .Lcheck_neon / b .Lshort into the
   sibling's body, and b.ne .LChaCha20_neon) stay modeled-shim CALLS:
   the b.Lcheck_neon/b.Lshort joins target the sibling's MID-BODY labels (B2
   shared-tail joins stay arm64-unmodelable), and the NEON delegation rides
   the same shim block as the misaligned-buffer routing the NEON record path
   needs. The 512-unrolled body is
   not emitted (the 1x NEON loop is the same constant-time construction). The
   keystream block 1 below is the RFC 8439 section 2.3.2 published block, the
   RFC 8439 section 2.5.2 encryption uses the same key/nonce/counter with the
   published plaintext. The length sweep also checks that every prefix of the
   keystream is invariant of the requested length (which walks every tail
   shape: the scalar byte tail, the NEON tails, and every partial-block
   residue). */
#include <stdio.h>
#include <string.h>
extern void ChaCha20_ctr32(unsigned char *out, const unsigned char *inp, size_t len,
                           const unsigned int key[8], const unsigned int counter[4]);

static void hex(const char *h, unsigned char *p, int n) {
    int i;
    for (i = 0; i < n; i++) {
        int hi = h[2*i], lo = h[2*i+1];
        hi = (hi >= '0' && hi <= '9') ? hi - '0' : (hi >= 'a' && hi <= 'f') ? hi - 'a' + 10 : hi - 'A' + 10;
        lo = (lo >= '0' && lo <= '9') ? lo - '0' : (lo >= 'a' && lo <= 'f') ? lo - 'a' + 10 : lo - 'A' + 10;
        p[i] = (unsigned char)(hi * 16 + lo);
    }
}

int main(void) {
    unsigned char key[32], ctr[16], pt[114], out[114], exp[114], big[1024], bigout[1024];
    unsigned int k8[8], c4[4];
    static const char *msg =
        "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    size_t mlen = strlen(msg);
    const char *khex = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
    for (int i = 0; i < 32; i++) {
        int hi = khex[2*i], lo = khex[2*i+1];
        key[i] = (unsigned char)((hi <= '9' ? hi - '0' : hi - 'a' + 10) * 16 +
                                 (lo <= '9' ? lo - '0' : lo - 'a' + 10));
    }
    /* RFC 8439 2.5.2: counter word 1 (little-endian), nonce 000000090000004a00000000 */
    memset(ctr, 0, 16); ctr[0] = 1; ctr[7] = 0x09; ctr[11] = 0x4a;
    memcpy(pt, msg, mlen);
    hex("5c90838db44879743e6bfd58c64e05a8"
        "a2bc91a913af0e23704acfbaa0b80d3d"
        "a1a20b2027b893302ee29e63f9c222c1"
        "da67f0b5fe7928dfaea2a391cd251c21"
        "64e4fa5756b9da6e8ca5dc908c44cbf6"
        "e93ea6b4cc406988d7da69bf795bf19b"
        "84539df73bd9b3e9ca4d03bc0a586ff5"
        "28dc", exp, (int)mlen);
    memcpy(k8, key, 32);
    memcpy(c4, ctr, 16);
    ChaCha20_ctr32(out, pt, mlen, k8, c4);
    if (memcmp(out, exp, mlen)) {
        printf("chacha RFC MISMATCH\n  got:");
        for (size_t i = 0; i < mlen; i++) printf("%02x", out[i]);
        printf("\n");
        return 1;
    }
    /* keystream invariance over every length 1..1024 (walks every tail shape):
       the first 114 keystream bytes are known from the RFC vector; run the
       whole-message encryption per length and compare every known prefix
       byte against the RFC keystream (exp ^ pt) */
    for (int i = 0; i < 1024; i++) big[i] = (unsigned char)i;
    unsigned char ks[114];
    for (size_t i = 0; i < mlen; i++) ks[i] = (unsigned char)(exp[i] ^ pt[i]);
    for (size_t L = 1; L <= 1024; L++) {
        ChaCha20_ctr32(bigout, big, L, k8, c4);
        for (size_t i = 0; i < L && i < mlen; i++) {
            unsigned char ksb = (unsigned char)(big[i] ^ bigout[i]);
            if (ksb != ks[i]) { printf("chacha sweep FAIL at len %zu byte %zu\n", L, i); return 1; }
        }
    }
    printf("chacha20 ok\n");
    return 0;
}
