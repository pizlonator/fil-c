# Frame-pointer-then-deeper-then-reset keying (review of the depth-aware pass).
# fprst establishes x29 with `mov x29, sp` right after the 48-byte prologue push
# (x29 = entry - 48, the establishment's depth), THEN lowers sp further with a
# constant `sub sp, sp, #16` (frame size 64: entry - 64 is the deepest sp), stores
# 118 at [sp, #32] at that deepest sp (frame coordinate 32 - 64 + 64 = 32), and
# only then restores sp with `mov sp, x29`. The restore is ABSOLUTE: sp := x29 =
# entry - 48, so the post-restore reload at [sp, #16] reads frame coordinate
# 16 - 48 + 64 = 32 — the same slot web the store keyed — and the function
# returns 118. Keying the restore at frameSize - fpOffset (the pre-fix model,
# correct only when x29 is established AT the deepest sp — the gcc idiom) puts
# the post-restore statement at the deepest sp (depth 64) instead, so the reload
# keys slot 16 while the store keyed slot 32: at HEAD (golden) this shape
# silently miscompiled and returned garbage (an unseeded web), not 118.
	.text
	.globl	fprst
	.type	fprst, %function
fprst:                          ;! long(void)
	stp	x29, x30, [sp, #-48]!
	mov	x29, sp
	sub	sp, sp, #16
	mov	x9, #118
	str	x9, [sp, #32]
	mov	sp, x29
	ldr	x10, [sp, #16]
	mov	x0, x10
	ldp	x29, x30, [sp], #48
	ret
	.size	fprst, .-fprst
	.section	.note.GNU-stack,"",@progbits
