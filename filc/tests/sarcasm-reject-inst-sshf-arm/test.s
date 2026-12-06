/* The sarcasm arm64 `.inst` decoder must reject this hand-encoded word: an `sshr v0.16b, v0.16b, #2` encoding -- the shift-by-immediate class */
	.text
	.globl	f
	.type	f, %function
f:	;! void()
	.inst	0x4f0e0402
	ret
	.size	f, .-f
	.section	.note.GNU-stack,"",@progbits
