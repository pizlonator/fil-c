/* A `//! global ptr` annotation on an adrp to a SAME-FILE data object is a
   conflict: same-file data materializes through the adrp/add:lo12: pair
   machinery (the getter would bypass the pair's data object). */
	.text
	.global	f
	.type	f, %function
f:                              //! void(ptr)
	adrp	x8, tbl //! global ptr
	ldr	x0, [x8, :lo12:tbl]
	ret
	.size	f, .-f
	.section	.rodata
	.align	3
tbl:
	.quad	1, 2, 3, 4
