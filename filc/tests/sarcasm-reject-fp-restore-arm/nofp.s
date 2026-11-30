# `mov sp, x29` with no frame-pointer establishment at all (arm64). x29 is the
# caller's frame pointer here (the body never writes it), so the restore's depth
# is not provable — the pre-fix model silently assumed frameSize - fpOffset with
# fpOffset 0, i.e. a restore to the deepest sp. Sarcasm rejects fail-closed: a
# sp restore from x29 requires the function to establish its own frame pointer
# (`mov x29, sp` or `add x29, sp, #imm`).
	.text
	.globl	nofp
	.type	nofp, %function
nofp:                           ;! long(void)
	stp	x29, x30, [sp, #-16]!
	mov	sp, x29
	ldp	x29, x30, [sp], #16
	ret
	.size	nofp, .-nofp
	.section	.note.GNU-stack,"",@progbits
