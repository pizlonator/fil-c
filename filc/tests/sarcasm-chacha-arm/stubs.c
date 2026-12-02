/* ChaCha20_ctr32 consults OPENSSL_armcap_P (the armcap-like extern global the
   patched perlasm materializes through `;! global ptr`); defining it here
   selects the scalar path for short inputs and the NEON path for long ones
   (this test keeps it 0 = not neonized, so the delegation
   ChaCha20_ctr32 -> ChaCha20_ctr32_dflt is exercised for every length). */
unsigned int OPENSSL_armcap_P = 0;
