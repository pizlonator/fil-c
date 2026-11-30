# The established-vs-SYNTH bypass flavor, with the access DOWNSTREAM of the
# merge (arm64). One path establishes x29 (`mov x29, sp` — anchor 0); the
# other path jumps to the join WITHOUT establishing, so it still carries the
# synthesized prologue's fp (FP_ANCHOR_SYNTH). The branch is laid out so the
# established path processes first, which is the order-dependent pre-fix
# miscompile: the join's first insn already propagated the numeric anchor to
# the one-instruction gap and the access beyond it, and the SYNTH re-arrival's
# poison never re-propagated (the fixpoint requeued only on first depth
# assignment) — the bypass path executed the access keyed at the established
# anchor with x29 still holding the caller's fp (silently garbage). The join
# poisons under joinAnchor and the poison must re-propagate, so the access
# rejects fail-closed.
	.text
	.globl	synbyp
	.type	synbyp, %function
synbyp:                         ;! long(long)
	stp	x29, x30, [sp, #-32]!
	cbnz	x0, .Lest
	b	.Ljoin
.Lest:
	mov	x29, sp
.Ljoin:
	mov	x9, #0
	ldr	x0, [x29, #8]
	ldp	x29, x30, [sp], #32
	ret
	.size	synbyp, .-synbyp
	.section	.note.GNU-stack,"",@progbits
