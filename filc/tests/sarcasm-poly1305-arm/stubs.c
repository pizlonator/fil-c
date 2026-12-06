/* poly1305_init consults OPENSSL_armcap_P through `adrp x17,
   OPENSSL_armcap_P ;! global ptr` and the sarcasm getter
   pizlonated_OPENSSL_armcap_P; the getter is an undefined symbol that the
   filcc-compiled definition below satisfies (this mirrors how the existing
   sarcasm-armv8-mont-arm test defines OPENSSL_armv8_rsa_neonized).

   ARMV7_NEON is bit 0 (1 << 0) in this tree's crypto/arm_arch.h. Under the
   round-4 re-gate the SARCASM build of poly1305-armv8.pl materializes only
   the generic pointers and runs no csel (the NEON body miscomputes; see
   projects/sarcasm/DESIGN.md "Re-gated"), so the bit is inert here — main.c
   still flips it to exercise the `;! global ptr` getter chain with both
   values, and the re-gated snapshot carries no NEON/SVE2 selection code at
   all. */
unsigned int OPENSSL_armcap_P = 0;
