/* The sarcasm arm64 `.inst` decoder must reject this hand-encoded word: a `movi v0.16b, #0` encoding -- the modified-immediate class carries an immediate */
	.text
	.globl	f
	.type	f, %function
f:	;! void()
	.inst	0x4f00e400
	ret
	.size	f, .-f
	.section	.note.GNU-stack,"",@progbits
