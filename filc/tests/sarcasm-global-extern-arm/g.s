/* Extern globals with `//! global ptr` on arm64: the flight pointer
   materializes by calling pizlonated_g (getter; x0=myth, x1=0 -> x0=intval,
   x1=lower), seeding the adrp's destination web as a pointer; the matching
   [xD, #:lo12:g] load strips to a plain checked access through that web, and
   register-indexed / ALU-derived accesses ride it like any pointer web. */
	.text
	.globl	arm_lea
	.type	arm_lea, @function
arm_lea:                        //! long(long)
	adrp	x8, g //! global ptr
	ldr	w0, [x8, x0, lsl #2]
	ret
	.size	arm_lea, .-arm_lea
	.globl	arm_direct
	.type	arm_direct, @function
arm_direct:                     //! long()
	adrp	x8, g //! global ptr
	ldr	w9, [x8, #:lo12:g]
	adrp	x10, g //! global ptr
	add	x10, x10, #4
	ldr	w10, [x10]
	adrp	x11, g //! global ptr
	add	x12, x11, #12
	ldr	w12, [x12]
	add	w0, w9, w10
	add	w0, w0, w12
	ret
	.size	arm_direct, .-arm_direct
	.globl	arm_store
	.type	arm_store, @function
arm_store:                      //! void(long,long)
	adrp	x8, g //! global ptr
	str	w1, [x8, x0, lsl #2]
	ret
	.size	arm_store, .-arm_store
