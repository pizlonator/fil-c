/* A single-register frame-pointer restore pop with NO matching push: the slot
   it would read was never provably written by this function's own prologue, so
   the fp-restore idiom's provenance fails and sarcasm rejects fail-closed
   instead of dropping a pop whose provenance is unprovable. */
	.text
	.globl	pop_nopush
	.type	pop_nopush, %function
pop_nopush:                     //! long(ptr)
	mov	x0, #5
	ldr	x29, [sp], #16
	ret
	.size	pop_nopush, .-pop_nopush
	.section	.note.GNU-stack,"",@progbits