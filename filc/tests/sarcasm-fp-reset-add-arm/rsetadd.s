/* `add sp, x29, #imm` — the sp-restore-from-frame-pointer form with an
   immediate offset (3 sites in ecp_nistz256-armv8.S: `add sp,x29,#0`), the
   add-form sibling of `mov sp, x29` ("reset"). sp := x29 + imm restores
   ABSOLUTELY to the frame-pointer anchor's depth minus imm, with the same
   fail-closed rules as the mov form (the anchor must be provably established
   and stable; a register offset rejects). The first function below mirrors
   sarcasm-fp-reset-arm-att (fprst) with the add form: rsetadd establishes x29
   right below the 48-byte push (x29 = entry - 48, anchor coordinate 16), THEN
   lowers sp further with a constant `sub sp, sp, #16` (frame size 64: the
   deepest sp is entry - 64), stores 118 at [sp, #32] at that deepest sp (frame
   coordinate 32), and only then restores sp with `add sp, x29, #0`. The
   restore is ABSOLUTE: sp := x29 = entry - 48, so the post-restore reload at
   [sp, #16] executes at depth 48 and reads frame coordinate 16 - 48 + 64 = 32
   — the same slot web the store keyed — and the function returns 118. The
   second function uses a NONZERO immediate (#16): the reset lands 16 bytes
   above the anchor's byte. The third is the exact ecp_nistz256 point_double
   shape (push 96, establish with `add x29, sp, #0`, allocate 128 deeper,
   `add sp,x29,#0`, reload the callee saves THROUGH x29). */
	.text
	.globl	rsetadd
	.type	rsetadd, %function
rsetadd:                        //! long(void)
	stp	x29, x30, [sp, #-48]!
	stp	x19, x20, [sp, #16]
	mov	x29, sp
	sub	sp, sp, #16
	mov	x9, #118
	str	x9, [sp, #32]
	add	sp, x29, #0
	ldr	x10, [sp, #16]
	ldp	x19, x20, [x29, #16]
	mov	x0, x10
	ldp	x29, x30, [sp], #48
	ret
	.size	rsetadd, .-rsetadd
	.globl	rsetadd_imm
	.type	rsetadd_imm, %function
rsetadd_imm:                    //! long(void)
	// the add form with a NONZERO immediate: sp := x29 + 16 lands 16 bytes
	// ABOVE the byte x29 names (depth 48 -> 32), the same absolute restore
	// skipping the 16 bytes the anchor-relative sub allocated below
	stp	x29, x30, [sp, #-48]!
	stp	x19, x20, [sp, #16]
	mov	x29, sp
	sub	sp, sp, #16
	mov	x9, #119
	str	x9, [sp, #32]
	add	sp, x29, #16
	ldr	x10, [sp, #0]
	ldp	x19, x20, [x29, #16]
	mov	x0, x10
	ldp	x29, x30, [sp], #48
	ret
	.size	rsetadd_imm, .-rsetadd_imm
	.globl	rsetadd_pair
	.type	rsetadd_pair, %function
rsetadd_pair:                   //! long(void)
	// the exact ecp_nistz256 point_double shape: push 96, establish, allocate
	// deeper, work, `add sp,x29,#0`, reload the callee saves THROUGH x29, pair pop
	stp	x29, x30, [sp, #-96]!
	stp	x19, x20, [sp, #16]
	add	x29, sp, #0
	sub	sp, sp, #128
	mov	x9, #55
	str	x9, [x29, #48]
	add	sp, x29, #0
	ldp	x19, x20, [x29, #16]
	ldr	x0, [x29, #48]
	ldp	x29, x30, [sp], #96
	ret
	.size	rsetadd_pair, .-rsetadd_pair
	.section	.note.GNU-stack,"",@progbits