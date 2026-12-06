	.text
	.globl	stack_disp
	.type	stack_disp, %function
stack_disp:                     ;! long(ptr,ptr,ptr,ptr,ptr,ptr,ptr,ptr,long)
	// extra (the 9th integer-class argument) is a yolo STACK argument: it
	// arrives at [entry_sp + 0], read here as [sp] before any frame push —
	// the frame pass redirects the read to the incoming-argument slot web.
	ldr	x8, [sp]
	cbz	x8, stack_variant
	// the fall-through body: sum *p1..*p8 + extra
	ldr	x9, [x0]
	ldr	x10, [x1]
	add	x9, x9, x10
	ldr	x10, [x2]
	add	x9, x9, x10
	ldr	x10, [x3]
	add	x9, x9, x10
	ldr	x10, [x4]
	add	x9, x9, x10
	ldr	x10, [x5]
	add	x9, x9, x10
	ldr	x10, [x6]
	add	x9, x9, x10
	ldr	x10, [x7]
	add	x9, x9, x10
	add	x0, x9, x8
	ret
	.size	stack_disp, .-stack_disp
	.type	stack_variant, %function
stack_variant:                  ;! long(ptr,ptr,ptr,ptr,ptr,ptr,ptr,ptr,long)
	// the tail-called body: the same sum (the incoming stack word must ride
	// the tail call), plus extra
	ldr	x9, [x0]
	ldr	x10, [x1]
	add	x9, x9, x10
	ldr	x10, [x2]
	add	x9, x9, x10
	ldr	x10, [x3]
	add	x9, x9, x10
	ldr	x10, [x4]
	add	x9, x9, x10
	ldr	x10, [x5]
	add	x9, x9, x10
	ldr	x10, [x6]
	add	x9, x9, x10
	ldr	x10, [x7]
	add	x9, x9, x10
	add	x0, x9, x8
	add	x0, x0, x8
	ret
	.size	stack_variant, .-stack_variant
	.section	.note.GNU-stack,"",@progbits
