/* aes-gcm-armv8-unroll8_64.S reads no OpenSSL globals (no OPENSSL_armcap_P
   access: the kernels are dispatched from C, which checks the armcap bits
   itself), so there is nothing to stub; this file exists to document that
   and to keep the test's file set parallel with the other sarcasm tests. */
