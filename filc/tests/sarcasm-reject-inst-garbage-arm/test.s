/* The sarcasm arm64 `.inst` decoder must reject this hand-encoded word: an unallocated (all-zero) encoding */
	.text
	.globl	f
	.type	f, %function
f:	;! void()
	.inst	0x00000000
	ret
	.size	f, .-f
	.section	.note.GNU-stack,"",@progbits
