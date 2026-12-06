/* The sarcasm arm64 `.inst` decoder must reject this hand-encoded word: an `fcmp s0, s1` encoding -- the scalar-FP compare writes NZCV */
	.text
	.globl	f
	.type	f, %function
f:	;! void()
	.inst	0x1e202000
	ret
	.size	f, .-f
	.section	.note.GNU-stack,"",@progbits
