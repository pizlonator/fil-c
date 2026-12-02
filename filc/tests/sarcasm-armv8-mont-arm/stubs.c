/* bn_mul_mont's dispatcher consults OPENSSL_armv8_rsa_neonized (the
   armcap-like extern global the patched perlasm materializes through
   `;! global ptr`); 0 here selects the scalar body for the vector sizes this
   test drives (num%4 != 0 routes to the scalar body regardless, but the
   global must exist to link). */
unsigned int OPENSSL_armv8_rsa_neonized = 0;
