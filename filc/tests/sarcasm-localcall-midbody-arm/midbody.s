// The aesni set_encrypt_key shape, reduced to arm64: a signatured function
// whose body `bl`s a MID-BODY label (a local subroutine INSIDE the function,
// placed after the function's ret — the pristine OpenSSL layout). The
// mid-body label resolves to a local subroutine whose region is a pristine
// copy of the owner's whole body entered at that label; the clone is the
// reachable code (here frame-free: registers only), appended to the caller
// once and executed once per call (the single callsite runs in a loop, like
// aesni's ten `call .Lkey_expansion_128`s; the clone's ret is a back edge, so
// the continuation gets a pollcheck).
	.text
	.globl	expand
	.type	expand, %function
	.p2align	2
expand:                         ;! long(ptr,long)
	mov	x10, x1             // rounds
.Lexpand_loop:
	mov	x9, x10
	bl	.Lexpand_round
	str	x9, [x0], #8
	sub	x10, x10, #1
	cbnz	x10, .Lexpand_loop
	mov	x0, xzr
	ret
	.align	4
.Lexpand_round:
	add	x9, x9, x9          // r9 = 2*rounds
	add	x9, x9, #1          // r9 = 2*rounds + 1
	ret
	.size	expand, .-expand
	.section	.note.GNU-stack,"",@progbits
