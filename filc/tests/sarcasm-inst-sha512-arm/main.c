/* SHA-512 and SHA3 known-answer tests through sarcasm's decoded `.inst`
   words (sha512h/sha512h2/sha512su0/sha512su1/eor3/rax1/xar/bcax as
   hand-encoded `.inst` words in sha512.s). */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>

void sha512_block_inst(void* ctx, void* inp, size_t blocks);
void sha3ops(void* out, void* in);

/* SHA-512("abc") digest, as the big-endian words of the final hash state. */
static const uint64_t sha512_abc_digest[8] = {
    0xddaf35a193617abaul, 0xcc417349ae204131ul, 0x12e6fa4e89a97ea2ul,
    0x0a9eeee64b55d39aul, 0x2192992a274fc1a8ul, 0x36ba3c23a3feebbdul,
    0x454d4423643ce80eul, 0x2a9ac94fa54ca49ful
};
/* The initial SHA-512 state (midstate before one block). */
static const uint64_t sha512_iv[8] = {
    0x6a09e667f3bcc908ul, 0xbb67ae8584caa73bul, 0x3c6ef372fe94f82bul,
    0xa54ff53a5f1d36f1ul, 0x510e527fade682d1ul, 0x9b05688c2b3e6c1ful,
    0x1f83d9abfb41bd6bul, 0x5be0cd19137e2179ul
};

/* The plain-C SHA3 ops the `.inst` words implement, on 64-bit lanes (the
   operand mappings per the ISA reference's Execute pseudocode:
   eor3 Vd,Vn,Vm,Va = Vn ^ Vm ^ Va
   rax1 Vd,Vn,Vm    = Vn ^ ROL64(Vm, 1)
   xar  Vd,Vn,Vm,#i = ROR64(Vn ^ Vm, i)
   bcax Vd,Vn,Vm,Va = Vn ^ (Vm & ~Va) */
static uint64_t rotr64(uint64_t v, unsigned n)
{
    n &= 63;
    if (!n) return v;
    return (v >> n) | (v << (64 - n));
}

int main()
{
    uint64_t* ctx = malloc(64);
    unsigned char* block = malloc(128);
    uint64_t* out = malloc(64);
    if (!ctx || !block || !out)
        return 1;

    memcpy(ctx, sha512_iv, 64);
    memset(block, 0, 128);
    block[0] = 'a';
    block[1] = 'b';
    block[2] = 'c';
    block[3] = 0x80;
    /* the length field: 24 bits of "abc" == 0x180 bits, big-endian */
    block[127] = 0x18; /* 24-bit message length, big-endian */
    sha512_block_inst(ctx, block, 1);
    if (memcmp(ctx, sha512_abc_digest, 64)) {
        printf("instsha512 BAD sha512\n");
        for (int i = 0; i < 8; i++)
            printf("  got[%d]=%016lx want=%016lx\n", i, ctx[i], sha512_abc_digest[i]);
        return 1;
    }

    /* The SHA3 `.inst` ops. */
    {
        uint64_t in[8], got[8];
        for (int i = 0; i < 8; i++)
            in[i] = 0x0123456789abcdeful * (uint64_t)(i + 1) + 0x9e3779b97f4a7c15ul;
        memset(got, 0, 64);
        sha3ops(got, in);
        int bad = 0;
        /* Register-to-word mapping: sha3ops loads v0 = in[0..1], v1 = in[2..3],
           v2 = in[4..5], v3 = in[6..7] (two 64-bit words per register), and
           stores v4/v5 at out[0..3] and v6/v7 at out[4..7]. Lane k (k = 0, 1)
           of each result register:
           eor3 v4 = v0 ^ v1 ^ v2
           rax1 v5 = v0 ^ ROL64(v1, 1)
           xar  v6 = ROR64(v0 ^ v1, 7)
           bcax v7 = v0 ^ (v1 & ~v3) */
        for (int k = 0; k < 2; k++) {
            uint64_t want;
            want = in[k] ^ in[2 + k] ^ in[4 + k];
            if (got[k] != want) bad = 1;
            want = in[k] ^ rotr64(in[2 + k], 63);   /* ROL by 1 */
            if (got[2 + k] != want) bad = 1;
            want = rotr64(in[k] ^ in[2 + k], 7);
            if (got[4 + k] != want) bad = 1;
            want = in[k] ^ (in[2 + k] & ~in[6 + k]);
            if (got[6 + k] != want) bad = 1;
        }
        if (bad) {
            for (int i = 0; i < 8; i++) printf("got[%d]=%016lx ", i, got[i]);
            printf("\n");
            printf("instsha512 BAD sha3ops\n");
            return 1;
        }
    }

    printf("inst sha512 ok\n");
    return 0;
}
