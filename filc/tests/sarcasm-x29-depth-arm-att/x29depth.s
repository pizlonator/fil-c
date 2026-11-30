# x29-based frame-slot accesses key at the fp ANCHOR coordinate (review round
# 4). The anchor is the frame coordinate of the byte x29 names:
# frameSize - establishmentDepth + delta. An establishment running at the
# DEEPEST sp (the gcc idiom) anchors at 0 (`mov x29, sp`) or at the
# establishment immediate (`add x29, sp, #imm`) — the coordinate space the
# pre-anchor pass keyed x29 accesses in (its fpOffset assumption) — so those
# shapes are corpus-neutral. A body that establishes x29 and THEN lowers sp
# further anchors at frameSize - establishmentDepth > 0: keying there makes an
# x29 spelling and an sp spelling of ONE physical byte key ONE slot web, which
# the fpOffset assumption broke (a silent unseeded-web read, not a rejection).
#
# x29rst is the round-4 repro: the store runs through x29 (x29 = entry - 48,
# frameSize 64, so the anchor is 64 - 48 + 0 = 16 and the stored byte keys web
# 16), sp is then lowered to entry - 64 and RESTORED with `mov sp, x29` (the
# reset lands at depth frameSize - anchor = 48), and the reload runs through
# sp at [sp] (coord 0 - 48 + 64 = 16 — the same web the store keyed), so the
# function returns 118. At HEAD (pre-depth-aware) both spellings keyed their
# plain displacements (0 and 0) and agreed by accident; the depth-aware pass
# WITHOUT the anchor keyed the store at fpOffset + 0 = 0 and the reload at
# 0 - 48 + 64 = 16 — two webs, and the unseeded reload returned stack garbage
# with no diagnostic (the silent regression this pins).
#
# x29mix spells the same physical byte through x29 at its own depth and
# through sp at its own depth with CONSISTENT arithmetic: x29 = entry - 48 and
# the store at [x29, #16] addresses entry - 32 (anchor 16 + displacement 16 =
# web 32); after `mov sp, x29` (depth 48) the reload at [sp, #16] addresses
# entry - 32 too (coord 16 - 48 + 64 = 32). Same web, same 118 — at HEAD the
# plain-displacement keying also agreed (16 vs 16), and the fpOffset keying
# split them (16 vs 32).
#
# gccmix is the gcc-idiom mixed-spelling pin: the establishment `mov x29, sp`
# runs at the DEEPEST sp (after the 32-byte push there is no further lowering,
# so depth 32 = frameSize and the anchor is 0 = fpOffset), and the store
# through x29 ([x29] — web 0) and the reload through sp ([sp] at the deepest
# sp — coord 0 - 32 + 32 = 0) key the same web under EVERY keying scheme (the
# anchor, the fpOffset assumption, and the plain displacement all agree) — the
# corpus-neutral-by-construction shape.
	.text
	.globl	x29rst
	.type	x29rst, %function
x29rst:                          ;! long(void)
	stp	x29, x30, [sp, #-48]!
	mov	x29, sp
	sub	sp, sp, #16
	mov	x9, #118
	str	x9, [x29]
	mov	sp, x29
	ldr	x10, [sp]
	mov	x0, x10
	ldp	x29, x30, [sp], #48
	ret
	.size	x29rst, .-x29rst

	.globl	x29mix
	.type	x29mix, %function
x29mix:                          ;! long(void)
	stp	x29, x30, [sp, #-48]!
	mov	x29, sp
	sub	sp, sp, #16
	mov	x9, #118
	str	x9, [x29, #16]
	mov	sp, x29
	ldr	x10, [sp, #16]
	mov	x0, x10
	ldp	x29, x30, [sp], #48
	ret
	.size	x29mix, .-x29mix

	.globl	gccmix
	.type	gccmix, %function
gccmix:                          ;! long(void)
	stp	x29, x30, [sp, #-32]!
	mov	x29, sp
	mov	x9, #118
	str	x9, [x29]
	ldr	x10, [sp]
	mov	x0, x10
	ldp	x29, x30, [sp], #32
	ret
	.size	gccmix, .-gccmix
	.section	.note.GNU-stack,"",@progbits
