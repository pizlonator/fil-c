/* The sarcasm arm64 `.inst` decoder must reject this hand-encoded word: a `dup v0.16b, w3` encoding -- the register fields name a general-purpose register */
	.text
	.globl	f
	.type	f, %function
f:	;! void()
	.inst	0x4e010c60
	ret
	.size	f, .-f
	.section	.note.GNU-stack,"",@progbits
