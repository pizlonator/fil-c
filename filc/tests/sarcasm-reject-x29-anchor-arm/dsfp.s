# Divergent establishments whose join the x29 access is DOWNSTREAM of (arm64).
# The two arms establish x29 at DIFFERENT resulting coordinates (x29 = entry -
# 0 + 8 through `add x29, sp, #8` at the deepest sp — anchor 8 — vs x29 =
# entry - 0 through `mov x29, sp` — anchor 0) and rejoin at .Ljoin, which is
# followed by ONE more instruction before the x29 access. The join at .Ljoin's
# first insn poisons the anchor there — but the poisoned state must
# RE-PROPAGATE to the successors the join already processed with its stale
# pre-join anchor (the fixpoint previously requeued only on first depth
# assignment, so the access after the gap keyed at whichever anchor won the
# race and SILENTLY MISCOMPILED: the 118-vs-77 shape below returned 118 on
# both paths). Poison is absorbing, so re-propagation converges and the access
# rejects fail-closed instead of keying at one path's anchor.
	.text
	.globl	dsfp
	.type	dsfp, %function
dsfp:                           ;! long(long)
	stp	x29, x30, [sp, #-64]!
	sub	sp, sp, #16
	mov	x9, #118
	str	x9, [sp, #8]
	mov	x9, #77
	str	x9, [sp, #16]
	cbz	x0, .Lelse
	add	x29, sp, #8
	b	.Ljoin
.Lelse:
	mov	x29, sp
.Ljoin:
	mov	x9, #0
	ldr	x0, [x29, #8]
	add	sp, sp, #16
	ldp	x29, x30, [sp], #64
	ret
	.size	dsfp, .-dsfp
	.section	.note.GNU-stack,"",@progbits
