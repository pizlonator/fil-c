/* The sarcasm arm64 `.inst` decoder accepts the SVE instruction families the
   openssl arm64 SVE perlasm emits (arm64_dotinst's SVE groups), but NOT the
   gather/scatter forms -- an SVE gather load addresses memory through z
   registers, which sarcasm cannot model (pointers live only in x registers).
   This is the chacha-armv8-sve.pl encoder's own gather opcode. */
	.text
	.globl	f
	.type	f, %function
f:	;! void()
	.inst	0x85204000	// ld1w {z0.s}, p0/z, [z0.s, x0]
	ret
	.size	f, .-f
	.section	.note.GNU-stack,"",@progbits
