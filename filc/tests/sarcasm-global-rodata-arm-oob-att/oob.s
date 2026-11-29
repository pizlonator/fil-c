	.text
	.globl	ktab_get
	.type	ktab_get, %function
ktab_get:                       ;! long(long)
	adrp	x2, ktab
	add	x2, x2, :lo12:ktab
	ldr	x1, [x2, x0, lsl #3]
	mov	x0, x1
	ret
	.size	ktab_get, .-ktab_get
	.section	.rodata
	.p2align	3
ktab:
	.quad	1, 2, 3, 4
	.section	.note.GNU-stack,"",@progbits
