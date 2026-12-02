// The aesv8-armx.S shape, reduced: a `bl` to an ENTRY-ADJACENT alias label of
// a signatured function (.Lenc immediately follows encfn:) claims the owner's
// WHOLE body as the clone region — frame setup included (the owner's own
// `stp x29,x30,[sp,#-16]!` / `add x29,sp,#0` prologue and the mirrored
// `ldr x29,[sp],#16` fp-restore pop). The clone executes in the CALLER's
// coordinate space: its stp is mid-body sp movement the depth fixpoint models,
// its stack slot keys at the CLONE's execution depth (never the caller's own
// slots), the fp pop carries in-clone provenance, and the clone's ret resumes
// the continuation at the callsite's depth/anchor (the local-ret state
// override). The caller interleaves its own frame-slot traffic to catch any
// slot-aliasing mistake.
	.text
	.globl	encfn
	.type	encfn, %function
	.p2align	2
encfn:                          ;! long(long)
.Lenc:
	stp	x29, x30, [sp, #-16]!
	add	x29, sp, #0
	mov	x4, #77
	str	x4, [sp, #8]
	ldr	x0, [sp, #8]
	ldr	x29, [sp], #16
	ret
	.size	encfn, .-encfn

	.globl	callfn
	.type	callfn, %function
	.p2align	2
callfn:                         ;! long(long)
	stp	x29, x30, [sp, #-16]!
	add	x29, sp, #0
	sub	sp, sp, #32
	mov	x5, #1000
	str	x5, [sp, #8]
	bl	.Lenc
	str	x0, [sp, #16]
	ldr	x6, [sp, #8]        // the caller's slot must still hold 1000
	add	x0, x0, x6
	bl	.Lenc               // a second call: the compare-chain ret dispatch
	str	x0, [sp, #24]
	ldr	x6, [sp, #8]        // and the caller's slot again
	ldr	x7, [sp, #16]
	add	x0, x0, x6
	add	x0, x0, x7
	add	sp, sp, #32
	ldp	x29, x30, [sp], #16
	ret
	.size	callfn, .-callfn
	.section	.note.GNU-stack,"",@progbits
