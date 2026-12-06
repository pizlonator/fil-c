/* The sarcasm arm64 `.inst` decoder must reject this hand-encoded word: a `ldr x0, [x1]` encoding -- bits[28:25] put it in the load/store space */
	.text
	.globl	f
	.type	f, %function
f:	;! void()
	.inst	0xb9400000
	ret
	.size	f, .-f
	.section	.note.GNU-stack,"",@progbits
