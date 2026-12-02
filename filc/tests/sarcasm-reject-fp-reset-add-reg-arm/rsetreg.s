/* `add sp, x29, <reg>` — the sp-restore-from-frame-pointer form with a
   REGISTER-valued offset. Its depth below entry is not provable (x3 could hold
   anything), so it is rejected fail-closed, exactly like the register-valued
   frame-pointer ESTABLISHMENT (`add x29, sp, x3`). */
	.text
	.globl	rsetreg
	.type	rsetreg, %function
rsetreg:                        //! long(ptr)
	mov	x3, #16
	stp	x29, x30, [sp, #-16]!
	mov	x29, sp
	sub	sp, sp, #64
	mov	x9, #7
	str	x9, [sp, #32]
	add	sp, x29, x3
	ldr	x0, [sp, #16]
	ret
	.size	rsetreg, .-rsetreg
	.section	.note.GNU-stack,"",@progbits