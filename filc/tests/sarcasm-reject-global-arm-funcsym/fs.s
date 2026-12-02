/* A `//! global ptr` annotation on an adrp to a SAME-FILE FUNCTION rejects at
   compile time: the getter (pizlonated_<fn>, which exists for every function)
   would hand the body the function OBJECT pointer, and the following
   [xD, #:lo12:fn] access would read the function object as data - a clean
   filc safety trap at runtime, but the spelling is meaningless up front. A
   function address materializes through `#! funcref` and its flight-pointer
   pair instead. */
	.text
	.global	f
	.type	f, %function
f:                              //! void(void)
	stp	x29, x30, [sp, #-16]!
	mov	x29, sp
	adrp	x8, g //! global ptr
	ldr	x0, [x8, :lo12:g]
	mov	sp, x29
	ldp	x29, x30, [sp], #16
	ret
	.size	f, .-f
	.global	g
	.type	g, %function
g:                              //! void(void)
	ret
	.size	g, .-g
