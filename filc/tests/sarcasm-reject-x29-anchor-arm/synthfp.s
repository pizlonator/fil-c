# A synthesized-only x29 frame-slot access (arm64, review round 4). The body
# never establishes x29 (`mov x29, sp` / `add x29, sp, #imm`), so x29 still
# holds the SYNTHESIZED prologue's frame pointer (`add x29, sp, layout.fpOff`
# with fpOff = layout.total - 16 — x29 = entry_sp - 16, body coordinate
# frameSize - 16). The author's displacement is not expressible in the body's
# own coordinate space, and the pre-anchor pass keyed such an access at the
# bare displacement — a guess. The fp-anchor pass rejects fail-closed: an
# x29-relative frame-slot access requires the function to establish its own
# frame pointer. (No corpus shape relied on the synthesized fp — every
# `[x29` access in filc/tests/sarcasm-* follows a body establishment.)
	.text
	.globl	synthfp
	.type	synthfp, %function
synthfp:                         ;! long(void)
	str	x0, [x29, #8]
	ret
	.size	synthfp, .-synthfp
	.section	.note.GNU-stack,"",@progbits
