// The arm64 twin of sarcasm-localcall-multicaller-att: two exported functions
// calling the SAME local subroutine (foo 3 times, bar 2) — each caller gets
// its own clone. worker: x9 = 5*x9 - 2 (custom convention: arg and result in
// x9, temp in x11 — the caller keeps its live values in x10, which the
// subroutine must not clobber: the clone's register effects ARE hardware
// clobbers, since reaching-definitions unions the subroutine's register
// effects with the caller's webs across the call boundary).
	.text
	.globl	foo
	.type	foo, %function
foo:                            ;! long(long)
	mov	x9, x0
	bl	worker
	mov	x10, x9
	add	x9, x10, #1
	bl	worker
	add	x10, x10, x9
	add	x9, x10, #1
	bl	worker
	add	x0, x10, x9
	ret
	.size	foo, .-foo
	.globl	bar
	.type	bar, %function
bar:                            ;! long(long)
	mov	x9, x0
	bl	worker
	mov	x10, x9
	add	x9, x10, x10
	bl	worker
	add	x0, x10, x9
	ret
	.size	bar, .-bar
	.type	worker, %function
worker:
	mov	x11, #5
	mul	x9, x9, x11
	sub	x9, x9, #2
	ret
	.size	worker, .-worker
	.section	.note.GNU-stack,"",@progbits
