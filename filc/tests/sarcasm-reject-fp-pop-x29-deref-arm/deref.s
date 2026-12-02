/* An x29-relative access AFTER the proven single-register frame-pointer
   restore pop (`ldr x29,[sp],#imm`) rejects fail-closed: the pop restored the
   CALLER's frame pointer into the hardware x29, while the modeled anchor still
   names the body's own byte - an access here would be checked against the
   body's slot web but would land in the caller's frame (a silent cross-frame
   read/write). Re-establish x29 (`mov x29, sp`) if the body needs a frame
   base after the pop. */
	.text
	.globl	f
	.type	f, %function
f:                              //! long(ptr)
	stp	x29, x30, [sp, #-48]!
	add	x29, sp, #0
	str	x0, [x29, #24]
	ldr	x29, [sp], #48
	ldr	x0, [x29, #24]
	ret
	.size	f, .-f
