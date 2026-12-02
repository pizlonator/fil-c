/* The single-register frame-pointer restore pop, `ldr x29,[sp],#imm` — the
   epilogue idiom's single form (23 sites across 9 openssl arm64 files, e.g.
   aesv8-armx.S). It is modeled exactly like the pair pop `ldp x29,x30,[sp],#N`:
   pure frame teardown, dropped after PROVENANCE is established — the body must
   contain an earlier push of x29 (the pair prologue `stp x29,x30,[sp,#-N]!`)
   whose saved slot the pop's depth provably matches (the pop pops exactly the
   slot the push pushed), and the pop must be a full-frame epilogue pop (its
   immediate equals the depth it executes at). The writeback's sp adjustment is
   tracked by the depth pass; the saved-fp slot read is boilerplate (the push
   wrote the caller's fp, which is not part of this frame's coordinate space).
   The shapes below mirror the openssl epilogues, including the leaf one where
   x30 is pushed but never popped (unroll12_eor3's "x30 is not popped later"). */
	.text
	.globl	pop_full
	.type	pop_full, %function
pop_full:                       //! long(ptr)
	stp	x29, x30, [sp, #-48]!
	stp	x19, x20, [sp, #16]
	add	x29, sp, #0
	str	x0, [x29, #24]
	mov	x9, #88
	str	x9, [x29, #16]
	ldr	x19, [x29, #16]
	ldr	x20, [sp, #32]
	add	sp, x29, #0
	ldp	x19, x20, [x29, #16]
	ldr	x0, [x29, #16]
	ldr	x29, [sp], #48
	ret
	.size	pop_full, .-pop_full
	.globl	pop_pair_then_single
	.type	pop_pair_then_single, %function
pop_pair_then_single:           //! long(ptr)
	stp	x29, x30, [sp, #-32]!
	add	x29, sp, #0
	mov	x9, #120
	str	x9, [x29, #16]
	ldr	x0, [x29, #16]
	ldr	x29, [sp], #32
	ret
	.size	pop_pair_then_single, .-pop_pair_then_single
	.globl	pop_no_lr_pop
	.type	pop_no_lr_pop, %function
pop_no_lr_pop:                  //! long(ptr)
	// the unroll12_eor3 shape: x30 pushed to stack but NOT popped later
	stp	x29, x30, [sp, #-80]!
	stp	x19, x20, [sp, #16]
	add	x29, sp, #0
	mov	x19, #7
	str	x19, [x29, #24]
	ldp	x19, x20, [sp, #16]
	ldr	x0, [x29, #24]
	ldr	x29, [sp], #80
	ret
	.size	pop_no_lr_pop, .-pop_no_lr_pop
	.globl	pop_early_exit
	.type	pop_early_exit, %function
pop_early_exit:                 //! long(ptr)
	// two epilogues, both popping the one prologue push
	stp	x29, x30, [sp, #-32]!
	add	x29, sp, #0
	cbnz	x0, .Lpop_ee_deep
	mov	x0, #41
	ldr	x29, [sp], #32
	ret
.Lpop_ee_deep:
	mov	x9, #42
	str	x9, [x29, #16]
	ldr	x0, [x29, #16]
	ldr	x29, [sp], #32
	ret
	.size	pop_early_exit, .-pop_early_exit
	.section	.note.GNU-stack,"",@progbits