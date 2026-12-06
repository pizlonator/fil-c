/* The sarcasm arm64 `.inst` decoder must reject this hand-encoded word: an `addp d0, v0.2d` scalar-pair encoding -- the pair spans two registers */
	.text
	.globl	f
	.type	f, %function
f:	;! void()
	.inst	0x5ef1b800
	ret
	.size	f, .-f
	.section	.note.GNU-stack,"",@progbits
