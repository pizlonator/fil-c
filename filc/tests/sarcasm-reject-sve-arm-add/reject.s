/* SVE2 SCLAMP is not one of the modeled SVE families (arm64_dotinst's SVE
   groups cover the instruction families OpenSSL's arm64 SVE perlasm emits);
   an unmodeled SVE vector instruction is rejected fail-closed. */
	.arch armv8-a+sve2
	.text
	.globl	f
	.type	f, %function
f:                              ;! void(ptr)
	sclamp	z0.s, z1.s, z2.s
	ret
	.size	f, .-f
	.section	.note.GNU-stack,"",@progbits
