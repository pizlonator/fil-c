/* The getter is an injected call (caller-saved clobbers + the fpSave/
   fpRestore vector preservation, with the injected pizlonated_* call
   transparent to the vector-width liveness exactly like the filc_* calls):
   every GPR and v-register value live across a `//! global ptr`
   materialization must survive. */
	.text
	.globl	clobber
	.type	clobber, @function
clobber:                        //! long()
	mov	x19, #11
	mov	x20, #22
	mov	x21, #33
	mov	x22, #44
	mov	x23, #55
	mov	x24, #66
	mov	x25, #77
	mov	x26, #88
	mov	x27, #99
	mov	x28, #110
	mov	w9, #0x3344
	movk	w9, #0x1122, lsl #16
	mov	v6.s[0], w9
	mov	w9, #0x7788
	movk	w9, #0x5566, lsl #16
	mov	v7.s[0], w9
	mov	w9, #0xbbcc
	movk	w9, #0x99aa, lsl #16
	mov	v16.s[0], w9
	mov	w9, #0xbeef
	movk	w9, #0xdead, lsl #16
	mov	v17.s[0], w9
	mov	w9, #0x0ffe
	movk	w9, #0x0ddc, lsl #16
	mov	v18.s[0], w9
	adrp	x8, g //! global ptr
	ldr	w9, [x8, #:lo12:g]
	adrp	x10, g //! global ptr
	add	x10, x10, #4
	ldr	w10, [x10]
	add	w9, w9, w10
	mov	w10, v6.s[0]
	add	w9, w9, w10
	mov	w10, v7.s[0]
	add	w9, w9, w10
	mov	w10, v16.s[0]
	add	w9, w9, w10
	mov	w10, v17.s[0]
	add	w9, w9, w10
	mov	w10, v18.s[0]
	add	w9, w9, w10
	add	w9, w9, w19
	add	w9, w9, w20
	add	w9, w9, w21
	add	w9, w9, w22
	add	w9, w9, w23
	add	w9, w9, w24
	add	w9, w9, w25
	add	w9, w9, w26
	add	w9, w9, w27
	add	w0, w9, w28
	ret
	.size	clobber, .-clobber
