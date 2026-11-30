# Divergent frame-pointer establishments across paths (arm64, review round 4).
# The two arms establish x29 at DIFFERENT resulting coordinates (x29 = entry -
# 0 through `mov x29, sp` at depth 0 — anchor frameSize - 0 + 0 = 0 — vs x29 =
# entry - 0 + 16 through `add x29, sp, #16` — anchor 0 - 0 + 16 = 16), and the
# join at .Ljoin merges the two anchors. A join of two differing numeric
# anchors POISONS the state (poison stays poison), so the x29 access at .Ljoin
# has no provable coordinate and rejects fail-closed instead of keying at
# whichever establishment the pre-anchor pass happened to scan last.
	.text
	.globl	divfp
	.type	divfp, %function
divfp:                           ;! long(long)
	cbz	x0, .Lelse
	mov	x29, sp
	b	.Ljoin
.Lelse:
	add	x29, sp, #16
.Ljoin:
	ldr	x0, [x29, #8]
	ret
	.size	divfp, .-divfp
	.section	.note.GNU-stack,"",@progbits
