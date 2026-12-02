/* A single-register fp-restore pop that is NOT the mirrored-epilogue shape: the
   pop releases more than the push pushed (32 vs 16), so it is not a full-frame
   epilogue pop and its sp bookkeeping would run the frame model past entry —
   reject fail-closed (the slot match alone is not enough; the pop must be the
   exact mirrored-epilogue shape, with its immediate equal to the depth it
   executes at). */
	.text
	.globl	pop_shape
	.type	pop_shape, %function
pop_shape:                      //! long(ptr)
	stp	x29, x30, [sp, #-16]!
	add	x29, sp, #0
	ldr	x0, [x29, #8]
	ldr	x29, [sp], #32
	ret
	.size	pop_shape, .-pop_shape
	.section	.note.GNU-stack,"",@progbits