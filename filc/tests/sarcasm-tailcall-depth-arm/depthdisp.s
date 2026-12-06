	.text
	.globl	depth_disp
	.type	depth_disp, %function
depth_disp:                     ;! long(long,long)
	// push a local, write v*2 into it (a depth-keyed frame slot), then:
	// mode != 0 -> tail-branch the variant, passing the local's content as
	// the callee's first argument (the outgoing window rides the real sp);
	// mode == 0 -> pop and return the local.
	sub	sp, sp, #16
	add	x9, x0, x0
	str	x9, [sp]
	ldr	x9, [sp]
	cbz	x1, 1f
	mov	x0, x9
	b	depth_variant
1:
	ldr	x0, [sp]
	add	sp, sp, #16
	ret
	.size	depth_disp, .-depth_disp
	.type	depth_variant, %function
depth_variant:                  ;! long(long,long)
	// the tail-called body: arg1 (the local's content = v*2) * 13 = 260
	mov	x10, #13
	mul	x0, x0, x10
	ret
	.size	depth_variant, .-depth_variant
	.section	.note.GNU-stack,"",@progbits
