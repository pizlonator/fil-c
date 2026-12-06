/* The sarcasm arm64 `.inst` decoder must reject this hand-encoded word: a `tbl v0.16b, {v0.16b, v1.16b}, v2.16b` encoding -- the register-list operand */
	.text
	.globl	f
	.type	f, %function
f:	;! void()
	.inst	0x4e022000
	ret
	.size	f, .-f
	.section	.note.GNU-stack,"",@progbits
