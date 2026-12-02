/* `add sp, x29, #imm` with a NEGATIVE immediate: sp := x29 + (-16) lands 16
   bytes BELOW the byte x29 names (depth = anchorDepth + 16 - the same algebra
   the positive form uses, dOut = resetDepth - imm, now with imm < 0). The
   first function parks distinct values in three neighboring slots, resets sp
   with # -16, and reloads through [sp]: the model must key the post-reset
   [sp] to the anchor+16 slot (the # -16 byte), not either neighbor. The
   second function stores through the post-reset [sp] and reloads through
   [x29, #-16] - both spellings must resolve to the same slot web. */
	.text
	.globl	rsetadd_neg
	.type	rsetadd_neg, %function
rsetadd_neg:                    //! long(void)
	stp	x29, x30, [sp, #-48]!
	mov	x29, sp
	sub	sp, sp, #48
	mov	x9, #42
	str	x9, [x29, #-16]		// the target byte (anchor + 16)
	mov	x9, #7
	str	x9, [x29, #-24]		// neighbor (anchor + 8)
	mov	x9, #9
	str	x9, [x29, #-8]		// neighbor (anchor + 24)
	add	sp, x29, #-16		// sp := x29 - 16
	ldr	x0, [sp]		// must read the 42, not a neighbor
	add	sp, x29, #0
	ldp	x29, x30, [sp], #48
	ret
	.size	rsetadd_neg, .-rsetadd_neg

	.globl	rsetadd_neg_rev
	.type	rsetadd_neg_rev, %function
rsetadd_neg_rev:                //! long(void)
	stp	x29, x30, [sp, #-48]!
	mov	x29, sp
	sub	sp, sp, #48
	mov	x9, #99
	str	x9, [x29, #-24]
	mov	x9, #77
	str	x9, [x29, #-8]
	add	sp, x29, #-16
	mov	x10, #55
	str	x10, [sp]		// store at anchor + 16 via sp
	ldr	x0, [x29, #-16]		// reload the same byte via the fp
	add	sp, x29, #0
	ldp	x29, x30, [sp], #48
	ret
	.size	rsetadd_neg_rev, .-rsetadd_neg_rev
