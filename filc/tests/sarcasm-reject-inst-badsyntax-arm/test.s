/* The sarcasm arm64 `.inst` decoder must reject this hand-encoded word: a non-hex (two-operand) `.inst` */
	.text
	.globl	f
	.type	f, %function
f:	;! void()
	.inst	0x4e284800, 0x4e285800
	ret
	.size	f, .-f
	.section	.note.GNU-stack,"",@progbits
