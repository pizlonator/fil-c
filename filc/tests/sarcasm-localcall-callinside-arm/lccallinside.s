// The arm64 twin of sarcasm-localcall-callinside-att: a local subroutine
// containing an ANNOTATED real call (the retaddr temp must stay live across
// it — IRC keeps it callee-saved or spilled). Convention: x9 -> x9; the sub
// marshals its argument into the AAPCS x0, calls the C function cfunc(x),
// and doubles the result.
	.text
	.globl	foo
	.type	foo, %function
foo:                            ;! long(long)
	mov	x9, x0
	bl	wrap
	mov	x10, x9
	add	x9, x10, #2
	bl	wrap
	add	x0, x10, x9
	ret
	.size	foo, .-foo
	.type	wrap, %function
wrap:
	mov	x0, x9
	bl	cfunc               ;! long(long)
	add	x9, x0, x0
	ret
	.size	wrap, .-wrap
	.section	.note.GNU-stack,"",@progbits
