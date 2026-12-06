/* Round-4 review regression: the REAL openssl arm64 dispatchers driven with
   FORCED OPENSSL_armcap_P bits, over BOTH buffer shapes (loose-slack and
   exactly-fitting), against the RFC 8439 vectors.

   Why this test exists: the round-3 enablement un-gated the SVE/SVE2
   advertisement (crypto/armcap.c) and the SVE dispatchers, and the
   verification claim "the vector paths are KAT-verified with forced armcap
   values" was false. Forcing the bits on this machine (aarch64, VL=128) and
   running these dispatchers through the sarcasm-built openssl reproduced:
   - ChaCha20_ctr32_sve: 15/27 VALUE_MISMATCHes in evpciph_chacha.txt; a
     direct 1MB call differs from the scalar path in ~996k of 1M bytes (EVERY
     64-byte block); with exactly-fitting buffers, a fail-closed filc
     bounds-check panic inside ChaCha20_ctr32_sve (the modeled SVE access
     check covers the full nregs*VL footprint, so the last predicated-off
     store block trips on an exactly-fitting allocation).
   - poly1305_blocks_sve2: wrong MACs then a filc panic (SIGTRAP).
   - poly1305_blocks_neon: wrong MACs (4/27 TAG_VALUE_MISMATCHes) and, under
     the round-3 SVE2-override, a stored function pointer corrupted by the
     flag-save (`mrs x19, nzcv` landed on the live merged-cap web) causing a
     filc function-call-check panic.
   - The SVE1 ChaCha20 body additionally CANNOT execute on this machine at
     all: VL=128 makes `cntw` return 4 and the body early-returns
     (`cmp $veclen,4; b.le .Lreturn`) leaving the length untouched, so the
     dispatcher's residual-length fallback routes everything to the scalar
     path — a "passing" forced-SVE1 run here is vacuous and the SVE1 body's
     arithmetic remains unverified.

   So the SVE/SVE2 routing and the Poly1305 NEON routing were RE-GATED
   (see projects/sarcasm/DESIGN.md "Re-gated" and crypto/armcap.c's
   __FILC__ gates): the SARCASM build does not advertise the SVE/SVE2 bits,
   does not build the SVE files, and its dispatchers carry no SVE dispatch
   code at all; poly1305_init materializes only the generic (scalar
   assembly) pointers and runs no csel. This test PROVES the re-gate end to
   end: forcing every SVE/SVE2 bit combination still yields exactly the
   RFC vectors (the scalar and — for ChaCha20 — NEON results), for both the
   loose-slack buffer shape that used to fail silently and the exact-fit
   shape that used to panic. ChaCha20's NEON body IS still routed and IS
   verified here (forced ARMV7_NEON runs the whole matrix clean).

   The dispatcher snapshots are the SARCASM-generated chacha-armv8.S and
   poly1305-armv8.S of the re-gated build (preprocessed: the arm_arch.h
   macros expand to nothing under the Fil-C openssl build — no BTI/PAC —
   and the armcap bit constants are folded), so the test exercises the
   exact dispatch shapes the real library runs. Driving the REAL openssl
   test binaries instead would require LD_LIBRARY_PATH to name the
   sarcasm-built projects/sarcastic-openssl4/ directory (openssl's harness
   does it via util/shlib_wrap.sh): without it the test binaries bind
   pizfix/lib/libcrypto.so.4 — the ZUNSAFE build — and silently test the
   wrong library (the round-4 review trap). Snapshots keep this test
   self-contained and honest. */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

extern unsigned int OPENSSL_armcap_P;

extern void ChaCha20_ctr32(unsigned char *out, const unsigned char *inp, size_t len,
                           const unsigned int key[8], const unsigned int counter[4]);

/* the poly1305-armv8.S entry points; poly1305_init stores the flight
   pointers (a (capability, intval) pair per pointer) into *func */
extern int poly1305_init(void *ctx, const unsigned char key[16], void *func);
extern void poly1305_blocks(void *ctx, const unsigned char *inp, size_t len, unsigned int padbit);
extern void poly1305_emit(void *ctx, unsigned char mac[16], const unsigned int nonce[4]);

typedef void (*poly1305_blocks_f)(void *ctx, const unsigned char *inp, size_t len, unsigned int padbit);
typedef void (*poly1305_emit_f)(void *ctx, unsigned char mac[16], const unsigned int nonce[4]);

static int fails = 0;

static void dump(const char *what, const unsigned char *p, size_t n) {
    printf("  %s got:", what);
    for (size_t i = 0; i < n && i < 32; i++) printf("%02x", p[i]);
    printf("%s\n", n > 32 ? "..." : "");
}

static void chacha_case(unsigned int armcap, const unsigned char *pt, unsigned char *exp, size_t len) {
    unsigned int k8[8], c4[4] = {1, 0x09000000u, 0x4a000000u, 0};
    memcpy(k8, "\x00\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f"
               "\x10\x11\x12\x13\x14\x15\x16\x17\x18\x19\x1a\x1b\x1c\x1d\x1e\x1f", 32);
    OPENSSL_armcap_P = armcap;
    /* loose-slack buffer: this is the shape that used to fail SILENTLY under
       the round-3 SVE routing (~996k of 1M bytes wrong) */
    unsigned char *loose = malloc(len + 4096);
    memset(loose, 0, len + 4096);
    ChaCha20_ctr32(loose, pt, len, k8, c4);
    if (memcmp(loose, exp, len)) {
        printf("chacha armcap=%#x LOOSE MISMATCH\n", armcap);
        dump("chacha", loose, len);
        fails++;
    }
    /* exactly-fitting buffer: this is the shape that used to hit the
       fail-closed filc bounds-check panic inside ChaCha20_ctr32_sve (the
       full-footprint SVE access check vs. an allocation of exactly len) */
    unsigned char *exact = malloc(len);
    memset(exact, 0, len);
    ChaCha20_ctr32(exact, pt, len, k8, c4);
    if (memcmp(exact, exp, len)) {
        printf("chacha armcap=%#x EXACT MISMATCH\n", armcap);
        dump("chacha", exact, len);
        fails++;
    }
    /* an exact-fit stack array too (the third allocation shape) */
    unsigned char stackexact[114];
    memset(stackexact, 0, sizeof(stackexact));
    ChaCha20_ctr32(stackexact, pt, len, k8, c4);
    if (memcmp(stackexact, exp, len)) {
        printf("chacha armcap=%#x STACK-EXACT MISMATCH\n", armcap);
        fails++;
    }
    free(loose);
    free(exact);
}

static void mac_with(poly1305_blocks_f blocks, poly1305_emit_f emit, void *ctx,
                     const unsigned char *msg, size_t len, const unsigned char *s,
                     const unsigned char *tag, unsigned int armcap, const char *shape,
                     const unsigned char *key, void *funcOut);

static void poly1305_case(unsigned int armcap, const unsigned char *key,
                          const unsigned char *msg, size_t len, const unsigned char *tag) {
    OPENSSL_armcap_P = armcap;
    /* Poly1305_Final passes ctx->nonce = key[16..32] (the RFC "s" half) as
       the emit's third argument — the asm emit loads it unconditionally, so
       it must be a real 16-byte buffer (a NULL there is a fail-closed filc
       null-object panic, which is correct Fil-C behavior for the C caller's
       contract). The blocks/emit flow below is the C caller's contract
       (crypto/poly1305/poly1305.c): whole 16-byte chunks go through with
       padbit=1 (the asm adds the 0x01 pad byte itself), and the final
       partial block is padded in DATA with the 1 bit and zeros and passed
       with padbit=0. */
    unsigned char s[16];
    memcpy(s, key + 16, 16);
    unsigned char ctxbuf[256];
    struct { poly1305_blocks_f blocks; poly1305_emit_f emit; } func;
    memset(ctxbuf, 0, sizeof(ctxbuf));
    memset(&func, 0, sizeof(func));
    if (poly1305_init(ctxbuf, key, &func) != 1 || !func.blocks || !func.emit) {
        printf("poly1305 armcap=%#x INIT FAILED\n", armcap);
        fails++;
        return;
    }
    unsigned char *loose = malloc(len + 128);
    memcpy(loose, msg, len);
    mac_with(func.blocks, func.emit, ctxbuf, loose, len, s, tag, armcap, "LOOSE", key, &func);
    /* exactly-fitting message buffer */
    unsigned char *exact = malloc(len);
    memcpy(exact, msg, len);
    mac_with(func.blocks, func.emit, ctxbuf, exact, len, s, tag, armcap, "EXACT", key, &func);
    free(loose);
    free(exact);
}

static void mac_with(poly1305_blocks_f blocks, poly1305_emit_f emit, void *ctx,
                     const unsigned char *msg, size_t len, const unsigned char *s,
                     const unsigned char *tag, unsigned int armcap, const char *shape,
                     const unsigned char *key, void *funcOut) {
    /* a fresh ctx per MAC: init stores the masked key + the hash state, so
       the buffer must be zeroed BEFORE the init, never after */
    memset(ctx, 0, 256);
    poly1305_init(ctx, key, funcOut);
    size_t whole = len & ~(size_t)15;
    if (whole)
        blocks(ctx, msg, whole, 1);
    if (len > whole) {
        unsigned char last[16];
        memset(last, 0, sizeof(last));
        memcpy(last, msg + whole, len - whole);
        last[len - whole] = 1; /* the pad bit rides IN the data for padbit=0 */
        blocks(ctx, last, 16, 0);
    }
    unsigned char mac[16];
    emit(ctx, mac, (const unsigned int *)s);
    if (memcmp(mac, tag, 16)) {
        printf("poly1305 armcap=%#x %s MAC MISMATCH\n", armcap, shape);
        dump("poly1305 mac", mac, 16);
        fails++;
    }
}

int main(void) {
    static const char *msg =
        "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    size_t mlen = strlen(msg);
    unsigned char pt[114], exp[114];
    memcpy(pt, msg, mlen);
    /* RFC 8439 2.5.2 ciphertext (key 000102..1f, nonce 000000090000004a00000000, counter 1) */
    static const char *cthex =
        "5c90838db44879743e6bfd58c64e05a8"
        "a2bc91a913af0e23704acfbaa0b80d3d"
        "a1a20b2027b893302ee29e63f9c222c1"
        "da67f0b5fe7928dfaea2a391cd251c21"
        "64e4fa5756b9da6e8ca5dc908c44cbf6"
        "e93ea6b4cc406988d7da69bf795bf19b"
        "84539df73bd9b3e9ca4d03bc0a586ff5"
        "28dc";
    for (int i = 0; i < (int)mlen; i++) {
        unsigned hi = cthex[2*i], lo = cthex[2*i+1];
        exp[i] = (unsigned char)((hi <= '9' ? hi - '0' : hi - 'a' + 10) * 16 +
                                 (lo <= '9' ? lo - '0' : lo - 'a' + 10));
    }
    /* the RFC 8439 2.5.2 AEAD one-time key: the first 32 keystream bytes of
       block 0 (counter 0, same key/nonce) — computed independently and
       cross-checked against a scalar chacha20 reference */
    static const char *polykeyhex = "928fd19103a3d9b39dd63039f678c4085"
                                    "440d46c7ce4f458a4ce9c574a3ee514";
    unsigned char polykey[32], polymsg[114], polytag[16];
    for (int i = 0; i < 32; i++) {
        unsigned hi = polykeyhex[2*i], lo = polykeyhex[2*i+1];
        polykey[i] = (unsigned char)((hi <= '9' ? hi - '0' : hi - 'a' + 10) * 16 +
                                     (lo <= '9' ? lo - '0' : lo - 'a' + 10));
    }
    memcpy(polymsg, exp, mlen);
    /* the MAC of the ciphertext over the derived one-time key (cross-checked
       against a Poly1305 reference implementation) */
    static const char *taghex = "c825a1586dca7bd4b9ab5ceabef8481c";
    for (int i = 0; i < 16; i++) {
        unsigned hi = taghex[2*i], lo = taghex[2*i+1];
        polytag[i] = (unsigned char)((hi <= '9' ? hi - '0' : hi - 'a' + 10) * 16 +
                                     (lo <= '9' ? lo - '0' : lo - 'a' + 10));
    }
    /* the published standalone RFC 8439 Poly1305 vector */
    static const char *rfckeyhex = "85d6be7857556d337f4452fe42d506a8"
                                   "0103808afb0db2fd4abff6af4149f51b";
    unsigned char rfckey[32];
    const char *rfcmsg = "Cryptographic Forum Research Group";
    for (int i = 0; i < 32; i++) {
        unsigned hi = rfckeyhex[2*i], lo = rfckeyhex[2*i+1];
        rfckey[i] = (unsigned char)((hi <= '9' ? hi - '0' : hi - 'a' + 10) * 16 +
                                    (lo <= '9' ? lo - '0' : lo - 'a' + 10));
    }
    static const char *rfctaghex = "a8061dc1305136c6c22b8baf0c0127a9";
    unsigned char rfctag[16];
    for (int i = 0; i < 16; i++) {
        unsigned hi = rfctaghex[2*i], lo = rfctaghex[2*i+1];
        rfctag[i] = (unsigned char)((hi <= '9' ? hi - '0' : hi - 'a' + 10) * 16 +
                                    (lo <= '9' ? lo - '0' : lo - 'a' + 10));
    }

    /* The dispatch matrix. 0 = natural scalar; 1 = NEON (ChaCha20's NEON body
       routes and verifies; Poly1305's NEON body is re-gated to the generic
       assembly path); 0x2000/0x4000/0x20000/0x26000 = the SVE/SVE2/SVE2-
       Poly1305 bits — under the re-gate these are INERT (not advertised by
       armcap.c, not dispatched, the SVE files not built), and the results
       stay the RFC vectors. Under the round-3 state every SVE case here
       either produced wrong ciphertext/MACs or panicked. */
    unsigned int cases[] = {0x0, 0x1, 0x2000, 0x4000, 0x6000, 0x20000, 0x26000};
    const char *names[] = {"scalar", "neon", "sve", "sve2", "sve+sve2",
                           "sve2-poly1305", "all-forced"};
    for (unsigned ci = 0; ci < sizeof(cases)/sizeof(cases[0]); ci++) {
        chacha_case(cases[ci], pt, exp, mlen);
        poly1305_case(cases[ci], polykey, polymsg, mlen, polytag);
        poly1305_case(cases[ci], rfckey, (const unsigned char *)rfcmsg,
                      strlen(rfcmsg), rfctag);
        printf("armcap=%s: checked\n", names[ci]);
    }

    if (fails) {
        printf("dispatch FAILED (%d case mismatches)\n", fails);
        return 1;
    }
    printf("dispatch ok (sve/sve2/poly1305-neon re-gated: forced bits are inert; "
           "chacha-neon verified)\n");
    return 0;
}
