/* A nonzero numeric offset through a `//! global ptr` web is rejected: the
   original program's offset was page-relative (adrp produced the PAGE
   address), but the getter returns the object's exact payload address, so
   the access would reach a different address than the original program. */
	.text
	.global	f
	.type	f, %function
f:                              //! void(ptr)
	adrp	x8, extg //! global ptr
	ldr	x0, [x8, #8]
	ret
	.size	f, .-f
