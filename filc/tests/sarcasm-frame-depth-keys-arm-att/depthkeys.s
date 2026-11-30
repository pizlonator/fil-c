# Ordinary-slot DEPTH-AWARE keying, independent of the yolo band (review round
# 3, the pre-existing narrow repro). nf takes one argument (x0) and runs two
# [sp]-relative stores at two DIFFERENT depths plus a reload at each: 111 is
# stored right after the prologue push (net -16: frame coordinate
# 0 - 16 + 32 = 16), 222 after a further `sub sp, sp, #16` (net -32: coordinate
# 0, the deepest sp), then [sp] is loaded at the deepest sp (coordinate 0 -> 222)
# and again after `add sp, sp, #16` releases it (net -16: coordinate 16 -> 111).
# One address keys one slot web at every depth, so the sum is 222 + 111 = 333.
# At HEAD the pass keyed every slot by its PLAIN displacement, so both stores
# landed on the same web (slot 0) and both loads read 222: the shape assembled
# and silently miscompiled to 444. The prologue push keeps every access here
# INSIDE the frame ([0, 32)): a store spelled at the raw entry sp in a function
# with no stack arguments would land in the band ABOVE the frame — the caller's
# own frame (its filc_frame header sits at [sp, #0]) — which is exactly what the
# bounds check rejects.
	.text
	.globl	nf
	.type	nf, %function
nf:                             ;! long(long)
	stp	x29, x30, [sp, #-16]!
	mov	x9, #111
	str	x9, [sp]
	sub	sp, sp, #16
	mov	x10, #222
	str	x10, [sp]
	ldr	x11, [sp]
	add	sp, sp, #16
	ldr	x12, [sp]
	add	x0, x11, x12
	ldp	x29, x30, [sp], #16
	ret
	.size	nf, .-nf
# The same depth-aware keying at a CALLSITE in a function with no stack
# arguments (so the depth term cannot ride the yolo path): nf2 allocates 48
# bytes (the push folds 32, the sub 16), releases 16, stores 99 into [sp]
# (frame coordinate 0 - 32 + 48 = 16), and calls take9 at that depth. The
# call's outgoing stack word 0 resolves at coordinate 8*0 + (48 - 32) = 16 —
# the SAME slot web the store keyed — so take9 receives 99. take9 reads its
# own ninth argument at [sp] (frameSize 0: coordinate 0 = band word 0 = its
# incoming AAPCS stack argument) and returns it. Keyed depth-free, the call
# would read the never-stored slot 0 instead.
	.globl	take9
	.type	take9, %function
take9:                          ;! long(ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, long)
	ldr	x10, [sp]
	mov	x0, x10
	ret
	.size	take9, .-take9
	.globl	nf2
	.type	nf2, %function
nf2:                            ;! long(ptr, long)
	stp	x29, x30, [sp, #-32]!
	sub	sp, sp, #16
	mov	x9, #99
	add	sp, sp, #16
	str	x9, [sp]
	bl	take9            ;! long(ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, long)
	ldp	x29, x30, [sp], #32
	ret
	.size	nf2, .-nf2
	.section	.note.GNU-stack,"",@progbits
