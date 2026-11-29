	.text
	.globl	badstore
	.type	badstore, %function
badstore:                       ;! void(long)
	adrp	x3, tab
	add	x3, x3, :lo12:tab
	str	x0, [x3]
	ret
	.size	badstore, .-badstore
	.section	.rodata
	.p2align	3
tab:
	.quad	1, 2, 3, 4
	.section	.note.GNU-stack,"",@progbits
