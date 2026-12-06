/* The sarcasm arm64 `.inst` decoder must reject this hand-encoded word: an unallocated hole inside the cryptographic four-register group */
	.text
	.globl	f
	.type	f, %function
f:	;! void()
	.inst	0xce761c32
	ret
	.size	f, .-f
	.section	.note.GNU-stack,"",@progbits
