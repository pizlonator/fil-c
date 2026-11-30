# Depth-aware incoming-argument keying (review round 3, repro A). in12b takes 12
# arguments: eight pointers (x0..x7) and four longs — arguments 9..12 are AAPCS
# STACK arguments arriving at [entry_sp + 8*i], i = 0..3. The body lowers sp 128
# bytes (the stp push folds 96 into the frame, the sub folds 32), then RAISES it
# 24 (the add) before the load, so the load executes at net -104 — NOT at the
# frame's deepest sp. The pre-depth-aware pass keyed every access by its plain
# displacement against the deepest sp, so `ldr x10, [sp, #128]` here keyed
# (128 - 128) / 8 = stack-argument slot 0 (argument 9) and read the WRONG
# argument (printed 1). The depth-aware coordinate is off - cumAdj + frameSize =
# 128 - 104 + 128 = 152, i.e. band word (152 - 128) / 8 = 3 = argument 12, so the
# function returns 4 (the caller passes args 9..12 = 1, 2, 3, 4).
	.text
	.globl	in12b
	.type	in12b, %function
in12b:                          ;! long(ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, long, long, long, long)
	stp	x29, x30, [sp, #-96]!
	sub	sp, sp, #32
	add	sp, sp, #24
	ldr	x10, [sp, #128]
	mov	x0, x10
	add	sp, sp, #8
	ldp	x29, x30, [sp], #96
	ret
	.size	in12b, .-in12b
	.section	.note.GNU-stack,"",@progbits
