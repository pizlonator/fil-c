# arm64 mirror of sarcasm-call-big-att: asm -> C calls with >6-word signatures. The
# callsite marshals dense fast-CC words 0..5 into x2..x7 and stores the rest into the
# outgoing stack-args window at [sp, #8*j], exactly like pizlonated clang (previously
# rejected: ">3 register args / >6 register argument words not yet supported").
# driver() itself takes an 11-word signature (5 pointers + 1 int), so the entry side
# is exercised at the same time; driver9() reads its 9th argument from the incoming
# AAPCS stack-argument area and FORWARDS it as the outgoing stack word of the call.
	.text
	.globl	driver
	.type	driver, %function
driver:                         ;! long(ptr, ptr, ptr, ptr, ptr, int)
	stp	x29, x30, [sp, #-96]!
	stp	x19, x20, [sp, #16]
	stp	x21, x22, [sp, #32]
	stp	x23, x24, [sp, #48]
	mov	x29, sp
	# park everything both calls need
	mov	x19, x0
	mov	x20, x1
	mov	x21, x2
	mov	x22, x3
	mov	x23, x4
	mov	x24, x5
	# cfn5(a, b, n): a and b already in x0/x1; n (x5) moves to x2
	mov	x2, x24
	bl	cfn5            ;! long(ptr, ptr, long)
	mov	x25, x0
	# cfn11(a, b, c, d, e, n): restore the argument registers
	mov	x0, x19
	mov	x1, x20
	mov	x2, x21
	mov	x3, x22
	mov	x4, x23
	mov	x5, x24
	bl	cfn11           ;! long(ptr, ptr, ptr, ptr, ptr, int)
	add	x0, x0, x25
	mov	x25, x0
	# cfnstr(a, b, 3, NULL): the 4th pointer's intval rides dense word 5 (x7)
	# while its capability lower is the FIRST outgoing window word — a pointer
	# straddling the register/stack boundary at a CALLSITE. The argument's web
	# is a plain zero (no capability), so the marshal stores a NULL lower.
	mov	x0, x19
	mov	x1, x20
	mov	x2, #3
	mov	x3, xzr
	bl	cfnstr          ;! long(ptr, ptr, long, ptr)
	add	x25, x25, x0
	# cfnstr(a, b, 4, d): same straddle with a REAL capability — its lower is
	# re-read from the argument's GC root slot (loadFrameSlot) into the window.
	mov	x0, x19
	mov	x1, x20
	mov	x2, #4
	mov	x3, x22
	bl	cfnstr          ;! long(ptr, ptr, long, ptr)
	add	x0, x0, x25
	ldp	x23, x24, [sp, #48]
	ldp	x21, x22, [sp, #32]
	ldp	x29, x30, [sp], #96
	ret
	.size	driver, .-driver
	# driver9 reads its own 9th argument from the incoming AAPCS stack-argument
	# area (above its frame) and forwards it as the 9th argument of an asm -> C
	# call (the outgoing stack word is an ordinary frame slot the callsite
	# marshalling re-emits into its outgoing window).
	.globl	driver9
	.type	driver9, %function
driver9:                        ;! long(ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, long)
	stp	x29, x30, [sp, #-96]!
	mov	x29, sp
	ldr	x9, [sp, #96]
	str	x9, [sp]
	bl	cfn9            ;! long(ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, long)
	ldp	x29, x30, [sp], #96
	ret
	.size	driver9, .-driver9
	# driver13 makes a 22-dense-word call whose eight pointer arguments are
	# DISTINCT computed values (all live across the call, consumed again after
	# it), on top of the parked originals — register pressure at the marshalling
	# point forces regalloc to spill, and the spilled webs reload INSIDE the
	# outgoing window (spillShift re-basing at render time).
	.globl	driver13
	.type	driver13, %function
driver13:                       ;! long(ptr)
	stp	x29, x30, [sp, #-160]!
	mov	x29, sp
	mov	x19, x0
	add	x0, x19, #8
	add	x1, x19, #16
	add	x2, x19, #24
	add	x3, x19, #32
	add	x4, x19, #40
	add	x5, x19, #48
	add	x6, x19, #56
	add	x7, x19, #64
	mov	x9, #1
	mov	x10, #2
	mov	x11, #3
	mov	x12, #4
	mov	x13, #5
	mov	x14, #6
	str	x9, [sp]
	str	x10, [sp, #8]
	str	x11, [sp, #16]
	str	x12, [sp, #24]
	str	x13, [sp, #32]
	str	x14, [sp, #40]
	bl	cfn12           ;! long(ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, long, long, long, long, long, long)
	add	x0, x0, x9
	add	x0, x0, x10
	add	x0, x0, x11
	add	x0, x0, x12
	add	x0, x0, x13
	add	x0, x0, x14
	ldp	x29, x30, [sp], #160
	ret
	.size	driver13, .-driver13
	.section	.note.GNU-stack,"",@progbits
