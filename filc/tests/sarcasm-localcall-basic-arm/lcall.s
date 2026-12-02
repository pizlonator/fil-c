// The arm64 twin of sarcasm-localcall-basic-att: a file-local subroutine with
// a custom register convention (arg in x9, result in x9), called twice from an
// exported function. Each call is an unconditional `b` to the per-caller
// clone; the clone's ret dispatches on the materialized continuation address
// (two calls -> two continuations -> the compare-chain dispatch).
	.text
	.global	foo
	.type	foo, %function
foo:                            ;! long(long)
	mov	x9, x0
	bl	lsub
	mov	x10, x9
	add	x10, x10, x10
	mov	x9, x10
	bl	lsub
	add	x0, x10, x9
	ret
	.size	foo, .-foo
	.type	lsub, %function
lsub:
	add	x9, x9, #1
	ret
	.size	lsub, .-lsub
	.section	.note.GNU-stack,"",@progbits
