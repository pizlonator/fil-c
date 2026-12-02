/* poly1305_init consults OPENSSL_armcap_P through `adrp x17,
   OPENSSL_armcap_P ;! global ptr` and the sarcasm getter
   pizlonated_OPENSSL_armcap_P; the getter is an undefined symbol that the
   filcc-compiled definition below satisfies (this mirrors how the existing
   sarcasm-armv8-mont-arm test defines OPENSSL_armv8_rsa_neonized).

   ARMV7_NEON is bit 0 (1 << 0) in this tree's crypto/arm_arch.h; setting it
   makes poly1305_init select the poly1305_blocks_neon/poly1305_emit_neon
   flight pointers, exercising the csel + funcref selection chain (main.c
   also flips the bit to 0 to exercise the scalar arm). */
unsigned int OPENSSL_armcap_P = 0;
