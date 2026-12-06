/* The dispatchers consult OPENSSL_armcap_P through `adrp xN,OPENSSL_armcap_P
   ;! global ptr` and the sarcasm getter pizlonated_OPENSSL_armcap_P; the
   getter is an undefined symbol that this filcc-compiled definition
   satisfies (mirroring the other sarcasm-*-arm tests). main.c sets the bits
   per case; under the re-gate the SVE/SVE2 bits are inert (the SARCASM
   dispatchers carry no SVE code and poly1305_init materializes only the
   generic pointers), while ARMV7_NEON routes ChaCha20 to its (verified) NEON
   body. */
unsigned int OPENSSL_armcap_P = 0;
