/* The sarcasm arm64 `.inst` decoder must reject this hand-encoded word: an annotation on a `.inst` line (nothing to guard or call) */
	.text
	.globl	f
	.type	f, %function
f:	;! void()
	.inst	0x4e284800	;! void(ptr)
	ret
	.size	f, .-f
	.section	.note.GNU-stack,"",@progbits
