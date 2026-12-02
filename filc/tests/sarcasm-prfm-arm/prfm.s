/* prfm — the prefetch HINT. A prfm architecturally never faults and has no
   data effect, so sarcasm passes it through verbatim with NO memory modeling
   (empty defs/uses, no access check — the arm64 counterpart of x86's prefetch*
   passthrough). The hint may name heap memory, a frame slot, or garbage: none
   of it can fault. Covers the openssl spellings (PLDL1KEEP upper case, the
   [x0,0] immediate-offset form), lowercase prfops, the unscaled prfum, a
   frame-relative hint, and a hint on a register that was overwritten (the
   stale address is harmless — the hint's operand registers are not modeled
   uses). Every load after a hint asserts the value it must produce. */
	.text
	.globl	pf_heap
	.type	pf_heap, %function
pf_heap:                        //! long(ptr)
	mov	x9, #77
	str	x9, [x0]
	prfm	PLDL1KEEP, [x0, 0]
	ldr	x0, [x0]
	ret
	.size	pf_heap, .-pf_heap
	.globl	pf_heap_shift
	.type	pf_heap_shift, %function
pf_heap_shift:                  //! long(ptr)
	mov	x9, #78
	str	x9, [x0]
	prfm	pldl1keep, [x0]
	ldr	x0, [x0]
	ret
	.size	pf_heap_shift, .-pf_heap_shift
	.globl	pf_prfum
	.type	pf_prfum, %function
pf_prfum:                       //! long(ptr)
	mov	x9, #31
	str	x9, [x0]
	prfum	PLDL1KEEP, [x0, #-8]
	ldr	x0, [x0]
	ret
	.size	pf_prfum, .-pf_prfum
	.globl	pf_frame
	.type	pf_frame, %function
pf_frame:                       //! long(ptr)
	stp	x29, x30, [sp, #-32]!
	add	x29, sp, #0
	mov	x9, #55
	str	x9, [x29, #16]
	prfm	PLDL1KEEP, [x29, #16]
	prfm	PLDL1KEEP, [sp, #16]
	ldr	x0, [x29, #16]
	ldp	x29, x30, [sp], #32
	ret
	.size	pf_frame, .-pf_frame
	.globl	pf_stale
	.type	pf_stale, %function
pf_stale:                       //! long(ptr)
	mov	x9, #66
	str	x9, [x0]
	mov	x10, x0
	mov	x0, #1
	// hint at a stale copy of the old pointer: x0's web was redefined, but a
	// prfm can never fault on any address, so the pass-through is sound
	prfm	PLDL1KEEP, [x10]
	ldr	x0, [x10]
	ret
	.size	pf_stale, .-pf_stale
	.section	.note.GNU-stack,"",@progbits