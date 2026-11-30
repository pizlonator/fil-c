# The issue #369 example, verbatim: void(ptr, ptr, ptr, long) is SEVEN fast-CC
# argument words on arm64 — words 0..5 pack into x2..x7 and word 6 (the long)
# arrives on the stack at [entry_sp + 0], which the entry unpack loads into the
# arg's yolo slot (x0). Previously rejected outright: ">3 register args not yet
# supported".
	.text
	.globl	add4
	.type	add4, %function
	.align 2
add4: ;! void(ptr, ptr, ptr, long)
	ldr	x4, [x1]
	ldr	x5, [x2]
	add	x4, x4, x5
	add	x4, x4, x3
	str	x4, [x0]
	ret
	.size	add4, .-add4
	.section	.note.GNU-stack,"",@progbits
