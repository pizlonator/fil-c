// A mutually recursive local-subroutine pair on arm64 (suba calls subb, subb
// calls suba): recursion is rejected on BOTH architectures — the local-call
// graph must be acyclic because each clone's continuations are fixed at
// compile time, so a re-entrant activation could never find its inner
// continuation. (Since the Round-C localcall port, NON-recursive arm64 local
// subroutine calls compile: see sarcasm-localcall-basic-arm and friends.)
	.text
	.globl	foo
	.type	foo, %function
foo:                            ;! long(long)
	mov	x9, x0
	bl	suba
	mov	x0, x9
	ret
	.size	foo, .-foo
	.type	suba, %function
suba:
	add	x9, x9, #1
	bl	subb
	ret
	.size	suba, .-suba
	.type	subb, %function
subb:
	add	x9, x9, #2
	bl	suba
	ret
	.size	subb, .-subb
	.section	.note.GNU-stack,"",@progbits
