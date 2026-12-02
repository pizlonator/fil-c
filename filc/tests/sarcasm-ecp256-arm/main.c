/* ecp_nistz256-armv8.S through the sarcasm arm64 backend: the runtime
   verification round F owed (the ecp machinery itself was only
   compile-/machinery-verified via sarcasm-global-export-arm until now --
   the real ecp_nistz256-armv8.S had never executed under filc).

   The test drives the exported P-256 field and point API with REAL NIST
   P-256 vectors, all computed with an independent Python big-int
   implementation of the curve (y^2 = x^3-3x+b mod p, Montgomery radix
   R = 2^256):

     - ecp_nistz256_to_mont(Gx)     == Gx*R mod p (to_mont multiplies by the
       file's .LRR = R^2 mod p and Montgomery-reduces: x*R^2*R^-1 = x*R)
     - ecp_nistz256_from_mont(.)    round-trips back to Gx
     - ecp_nistz256_mul_mont        == Gx*Gy*R mod p
     - ecp_nistz256_sqr_mont        == Gx*Gx*R mod p
     - ecp_nistz256_ord_sqr_mont    in the curve-order domain (mod n)
     - ecp_nistz256_point_add/point_add_affine/point_double: 2G, 3G and 4G
       -- the actual generator multiples, normalized from the asm's Jacobian
       outputs through a Montgomery-domain Fermat inversion (built from the
       exported sqr_mont/mul_mont) and checked against their affine
       Montgomery coordinates; the plain 2G matches the published SEC2/NIST
       value (x = 7cf27b188d034f7e...)
     - point_add_affine commutativity (G+2G vs 2G+G, G+3G vs 3G+G)
     - field identities: mul_by_2 == add(x,x), div_by_2 inverts mul_by_2,
       sub(a,b)+b == a, neg(a)+a == 0, mul_by_3 == mul_by_2(x)+x

   On this target the point functions take JACOBIAN in/out arguments
   (P256_POINT: x, y, z -- the arm64 asm reads in1_z at +64 in
   point_add_affine; only the second addend is P256_POINT_AFFINE).

   Every word array is little-endian, the asm's layout.  The .LRR/.Lpoly/
   .Lord constants in the .s were cross-checked against the same
   computations.  */

#include <stdio.h>
#include <stdint.h>
#include <string.h>

typedef unsigned long u64;

extern void ecp_nistz256_to_mont(u64 r[4], const u64 a[4]);
extern void ecp_nistz256_from_mont(u64 r[4], const u64 a[4]);
extern void ecp_nistz256_mul_mont(u64 r[4], const u64 a[4], const u64 b[4]);
extern void ecp_nistz256_sqr_mont(u64 r[4], const u64 a[4]);
extern void ecp_nistz256_add(u64 r[4], const u64 a[4], const u64 b[4]);
extern void ecp_nistz256_sub(u64 r[4], const u64 a[4], const u64 b[4]);
extern void ecp_nistz256_mul_by_2(u64 r[4], const u64 a[4]);
extern void ecp_nistz256_mul_by_3(u64 r[4], const u64 a[4]);
extern void ecp_nistz256_div_by_2(u64 r[4], const u64 a[4]);
extern void ecp_nistz256_neg(u64 r[4], const u64 a[4]);
extern void ecp_nistz256_ord_mul_mont(u64 r[4], const u64 a[4], const u64 b[4]);
extern void ecp_nistz256_ord_sqr_mont(u64 r[4], const u64 a[4], long n);
extern void ecp_nistz256_point_double(u64 r[12], const u64 a[12]);
extern void ecp_nistz256_point_add(u64 r[12], const u64 a[12], const u64 b[12]);
extern void ecp_nistz256_point_add_affine(u64 r[12], const u64 a[12],
    const u64 b[8]);

/* the NIST P-256 generator, plain (non-Montgomery), little-endian words:
   x = 6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296
   y = 4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5 */
static const u64 Gx[4] = {
    0xf4a13945d898c296UL, 0x77037d812deb33a0UL,
    0xf8bce6e563a440f2UL, 0x6b17d1f2e12c4247UL,
};
static const u64 Gy[4] = {
    0xcbb6406837bf51f5UL, 0x2bce33576b315eceUL,
    0x8ee7eb4a7c0f9e16UL, 0x4fe342e2fe1a7f9bUL,
};

/* expected to_mont(Gx) = Gx*R mod p */
static const u64 Gx_mont[4] = {
    0x79e730d418a9143cUL, 0x75ba95fc5fedb601UL,
    0x79fb732b77622510UL, 0x18905f76a53755c6UL,
};
/* expected to_mont(Gy) = Gy*R mod p */
static const u64 Gy_mont[4] = {
    0xddf25357ce95560aUL, 0x8b4ab8e4ba19e45cUL,
    0xd2e88688dd21f325UL, 0x8571ff1825885d85UL,
};
/* expected mul_mont(Gx_mont, Gy_mont) = Gx*Gy*R mod p */
static const u64 mul_gxgy_want[4] = {
    0x49131dd62dfa1c7dUL, 0x04b39b8a74bd829aUL,
    0x2c6c94e2b940cc5aUL, 0x64cfe5d68f68c3f4UL,
};
/* expected sqr_mont(Gx_mont) = Gx*Gx*R mod p */
static const u64 sqr_gx_want[4] = {
    0x0b265d0755686dc7UL, 0x29cf115a4ce8a1bcUL,
    0x5e57eb53eb9b15e1UL, 0xec775624ee15be17UL,
};
/* the generator x in order-Montgomery form: Gx*Rn mod n (order n; the
   order-domain Montgomery radix Rn = 2^256 mod n) */
static const u64 Gx_ord_mont[4] = {
    0x9e38e7575e24b5ffUL, 0xc168b2c5333939f7UL,
    0xb45c5045fa01c5a1UL, 0xdc9c326f3aa4fd50UL,
};
/* expected ord_sqr_mont(Gx_ord_mont) = Gx*Gx*Rn mod n */
static const u64 ord_sqr_want[4] = {
    0x587f83e25b4bb94cUL, 0x3c8c1c7fd1a77924UL,
    0x579480fedee980a8UL, 0x183a97ed136bb60aUL,
};

/* the affine multiples of G in MONTGOMERY form ((x,y) pairs of 4-word
   limbs).  Plain values, for the record:
     2G = (7cf27b188d034f7e8a52380304b51ac3c08969e277f21b35a60b48fc47669978,
           07775510db8ed040293d9ac69f7430dbba7dade63ce982299e04b79d227873d1)
     3G = (5ecbe4d1a6330a44c8f7ef951d4bf165e6c6b721efada985fb41661bc6e7fd6c,
           8734640c4998ff7e374b06ce1a64a2ecd82ab036384fb83d9a79b127a27d5032)
     4G = (e2534a3532d08fbba02dde659ee62bd0031fe2db785596ef509302446b030852,
           e0f1575a4c633cc719dfee5fda862d764efc96c3f30ee0055c42c23f184ed8c6) */
static const u64 P2_want[8] = {
    0x850046d410ddd64dUL, 0xaa6ae3c1a433827dUL,
    0x732205038d1490d9UL, 0xf6bb32e43dcf3a3bUL,   /* 2G.x * R mod p */
    0x2f3648d361bee1a5UL, 0x152cd7cbeb236ff8UL,
    0x19a8fb0e92042dbeUL, 0x78c577510a5b8a3bUL,   /* 2G.y * R mod p */
};
static const u64 P3_want[8] = {
    0xffac3f904eebc127UL, 0xb027f84a087d81fbUL,
    0x66ad77dd87cbbc98UL, 0x26936a3fb6ff747eUL,   /* 3G.x * R mod p */
    0xb04c5c1fc983a7ebUL, 0x583e47ad0861fe1aUL,
    0x788208311a2ee98eUL, 0xd5f06a29e587cc07UL,   /* 3G.y * R mod p */
};
static const u64 P4_want[8] = {
    0x74b0b50d46918dccUL, 0x4650a6edc623c173UL,
    0x0cdaacace8100af2UL, 0x577362f541b0176bUL,   /* 4G.x * R mod p */
    0x2d96f24ce4cbaba6UL, 0x17628471fad6f447UL,
    0x6b6c36dee5ddd22eUL, 0x84b14c394c5ab863UL,   /* 4G.y * R mod p */
};

/* p-2 (the Fermat exponent), little-endian words */
static const u64 p_minus_2[4] = {
    0xfffffffffffffffdUL, 0x00000000ffffffffUL,
    0x0000000000000000UL, 0xffffffff00000001UL,
};

static int failed;

static void fail(const char *what) {
    printf("FAILED: %s\n", what);
    failed = 1;
}

static void check4(const char *what, const u64 got[4], const u64 want[4]) {
    if (memcmp(got, want, 32)) {
        printf("  got  %016lx %016lx %016lx %016lx\n",
               got[0], got[1], got[2], got[3]);
        printf("  want %016lx %016lx %016lx %016lx\n",
               want[0], want[1], want[2], want[3]);
        fail(what);
    } else {
        printf("%s ok\n", what);
    }
}

static void check8(const char *what, const u64 got[8], const u64 want[8]) {
    if (memcmp(got, want, 64)) {
        printf("  got  x %016lx %016lx %016lx %016lx\n",
               got[0], got[1], got[2], got[3]);
        printf("  want x %016lx %016lx %016lx %016lx\n",
               want[0], want[1], want[2], want[3]);
        printf("  got  y %016lx %016lx %016lx %016lx\n",
               got[4], got[5], got[6], got[7]);
        printf("  want y %016lx %016lx %016lx %016lx\n",
               want[4], want[5], want[6], want[7]);
        fail(what);
    } else {
        printf("%s ok\n", what);
    }
}

/* mont(a)^p-2 through the exported sqr_mont/mul_mont: the Montgomery-form
   ops mirror plain-field multiplication on the represented values, so the
   chain yields mont(a^-1) by Fermat's little theorem. */
static void inv256(u64 r[4], const u64 a_mont[4]) {
    u64 acc[4], t[4];
    int i, bit;

    acc[0] = a_mont[0]; acc[1] = a_mont[1];
    acc[2] = a_mont[2]; acc[3] = a_mont[3];
    /* left-to-right binary exponentiation over all 256 bits, starting with
       the accumulator at mont(a): the standard shape skips the leading 1
       bit of the exponent (p-2 < 2^256, top word 0xffffffff00000001, whose
       top bit is 1). */
    for (i = 3; i >= 0; i--) {
        u64 mask;
        int first = (i == 3);
        for (mask = 0x8000000000000000UL; mask != 0; mask >>= 1) {
            if (first && (p_minus_2[i] & mask)) {
                /* skip the leading 1: acc already holds mont(a) */
                first = 0;
                continue;
            }
            first = 0;
            ecp_nistz256_sqr_mont(acc, acc);
            bit = (p_minus_2[i] & mask) != 0;
            if (bit) {
                ecp_nistz256_mul_mont(t, acc, a_mont);
                acc[0] = t[0]; acc[1] = t[1];
                acc[2] = t[2]; acc[3] = t[3];
            }
        }
    }
    r[0] = acc[0]; r[1] = acc[1]; r[2] = acc[2]; r[3] = acc[3];
}

/* Jacobian (X,Y,Z) -> affine Montgomery (x = X/Z^2, y = Y/Z^3), through the
   field API's Montgomery inverse */
static void jacobian_to_affine(u64 out[8], const u64 in[12]) {
    u64 invz[4], t[4];

    inv256(invz, in + 8);                /* mont(Z^-1) */
    ecp_nistz256_mul_mont(t, in, invz);  /* mont(X*Z^-1) */
    ecp_nistz256_mul_mont(out, t, invz); /* mont(X*Z^-2) = mont(x_aff) */
    ecp_nistz256_mul_mont(t, in + 4, invz);
    ecp_nistz256_mul_mont(out + 4, t, invz);
    ecp_nistz256_mul_mont(out + 4, out + 4, invz); /* mont(Y*Z^-3) */
}

int main(void) {
    u64 t[4], t2[4], t3[4];

    /* --- field API against precomputed Montgomery vectors ---------------- */
    ecp_nistz256_to_mont(t, Gx);
    check4("to_mont(Gx)", t, Gx_mont);
    ecp_nistz256_to_mont(t, Gy);
    check4("to_mont(Gy)", t, Gy_mont);

    ecp_nistz256_from_mont(t, Gx_mont);
    check4("from_mont(to_mont(Gx)) round trip", t, Gx);

    ecp_nistz256_mul_mont(t, Gx_mont, Gy_mont);
    check4("mul_mont(Gx_mont, Gy_mont)", t, mul_gxgy_want);

    ecp_nistz256_sqr_mont(t, Gx_mont);
    check4("sqr_mont(Gx_mont)", t, sqr_gx_want);

    ecp_nistz256_ord_sqr_mont(t, Gx_ord_mont, 1);
    check4("ord_sqr_mont(Gx_ord_mont, 1)", t, ord_sqr_want);

    /* --- field identities (self-consistency) ----------------------------- */
    ecp_nistz256_add(t, Gx_mont, Gx_mont);
    ecp_nistz256_mul_by_2(t2, Gx_mont);
    check4("mul_by_2(x) == add(x, x)", t2, t);

    ecp_nistz256_div_by_2(t3, t2);
    check4("div_by_2(mul_by_2(x)) == x", t3, Gx_mont);

    ecp_nistz256_sub(t, Gx_mont, Gy_mont);
    ecp_nistz256_add(t2, t, Gy_mont);
    check4("sub(a, b) + b == a", t2, Gx_mont);

    ecp_nistz256_neg(t, Gx_mont);
    ecp_nistz256_add(t2, t, Gx_mont);
    {
        static const u64 zero[4] = { 0, 0, 0, 0 };
        check4("neg(a) + a == 0", t2, zero);
    }

    ecp_nistz256_mul_by_3(t, Gx_mont);
    ecp_nistz256_mul_by_2(t2, Gx_mont);
    ecp_nistz256_add(t3, t2, Gx_mont);
    check4("mul_by_3(x) == mul_by_2(x) + x", t, t3);

    /* the inversion helper itself: inv(Gx_mont)*Gx_mont == mont(1) */
    {
        u64 inv[4], one[4], mont1[4];
        /* mont(1) = R mod p = 1, 0xffffffff00000000, ffffffffffffffff,
           0xfffffffe00000000 (the file's own Montgomery-one constant) */
        mont1[0] = 0x0000000000000001UL;
        mont1[1] = 0xffffffff00000000UL;
        mont1[2] = 0xffffffffffffffffUL;
        mont1[3] = 0x00000000fffffffeUL;
        inv256(inv, Gx_mont);
        ecp_nistz256_mul_mont(one, inv, Gx_mont);
        check4("inv256(Gx_mont) * Gx_mont == mont(1)", one, mont1);
    }

    /* --- REAL point arithmetic against NIST multiples of G --------------- */
    {
        u64 G_aff[8];                       /* G, affine Montgomery */
        u64 Gj[12];                         /* G, Jacobian Montgomery (z=1) */
        u64 P2j[12], P3j[12], P4j[12], P3bj[12], P4bj[12];
        u64 P2a[8], P3a[8], P4a[8], P3ba[8], P4ba[8], P2da[8];

        memcpy(G_aff, Gx_mont, 32);
        memcpy(G_aff + 4, Gy_mont, 32);
        memcpy(Gj, Gx_mont, 32);
        memcpy(Gj + 4, Gy_mont, 32);
        Gj[8] = 0x0000000000000001UL;       /* z = mont(1) = R mod p */
        Gj[9] = 0xffffffff00000000UL;
        Gj[10] = 0xffffffffffffffffUL;
        Gj[11] = 0x00000000fffffffeUL;

        /* 2G two ways: the Jacobian adder handles the equal-input case
           (upstream semantics) and the dedicated doubler. */
        ecp_nistz256_point_add(P2j, Gj, Gj);
        jacobian_to_affine(P2a, P2j);
        check8("point_add(G, G) == 2G", P2a, P2_want);
        ecp_nistz256_point_double(P2j, Gj);
        jacobian_to_affine(P2da, P2j);
        check8("point_double(G) == 2G", P2da, P2_want);

        /* add_affine with DISTINCT operands (upstream's add_affine carries
           no equal-input doubling case -- the a==b degenerate input is the
           caller's to avoid, exactly as in the x86_64 sibling) */
        ecp_nistz256_point_add_affine(P3j, P2j, G_aff);
        jacobian_to_affine(P3a, P3j);
        check8("point_add_affine(2G, G) == 3G", P3a, P3_want);

        ecp_nistz256_point_add_affine(P4j, P3j, G_aff);
        jacobian_to_affine(P4a, P4j);
        check8("point_add_affine(3G, G) == 4G", P4a, P4_want);

        /* commutativity of the affine adder */
        ecp_nistz256_point_add_affine(P3bj, Gj, P2a);
        jacobian_to_affine(P3ba, P3bj);
        check8("point_add_affine(G, 2G) == 3G (commuted)", P3ba, P3_want);
        ecp_nistz256_point_add_affine(P4bj, Gj, P3a);
        jacobian_to_affine(P4ba, P4bj);
        check8("point_add_affine(G, 3G) == 4G (commuted)", P4ba, P4_want);

        /* the full-Jacobian adder: point_add(2G, G) == 3G */
        {
            u64 Qj[12], Qa[8];
            ecp_nistz256_point_add(Qj, P2j, Gj);
            jacobian_to_affine(Qa, Qj);
            check8("point_add(2G, G) == 3G", Qa, P3_want);
        }
    }

    if (failed)
        return 1;

    printf("ecp_nistz256-armv8 ok\n");
    return 0;
}
