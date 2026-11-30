# The wide callee for sarcasm-bigsig8-thunk-arm: long(ptr,ptr,ptr,ptr,ptr,long,long,long,long)
# is FOURTEEN fast-CC argument words — words 0..5 in x2..x7, words 6..13 on the stack at
# [entry_sp + 0..63]. Its 9th argument (n4) is an AAPCS stack argument the body reads at
# [sp, #64] (above its own 64-byte frame). Because this module is linked with its
# pizlonatedFI<sig>_extbig8 aliases localized (ver.ld), the exe's own callsite-resolver
# thunks are what run — exercising their fast tail-call path (stack words flow through
# in place) and, on a signature mismatch, their generic buffer-CC path (stack words read
# back from above the thunk frame) against THIS function's own 2ET generic thunk, which
# builds the same outgoing window from the CC buffer.
	.text
	.globl	extbig8
	.type	extbig8, %function
extbig8:                        ;! long(ptr, ptr, ptr, ptr, ptr, long, long, long, long)
	stp	x29, x30, [sp, #-64]!
	mov	x29, sp
	ldr	x9, [sp, #64]
	ldr	x10, [x0]
	ldr	x11, [x1]
	ldr	x12, [x2]
	ldr	x13, [x3]
	ldr	x14, [x4]
	add	x10, x10, x11
	add	x10, x10, x12
	add	x10, x10, x13
	add	x10, x10, x14
	add	x10, x10, x5, lsl #1
	add	x10, x10, x6, lsl #2
	add	x10, x10, x7, lsl #3
	add	x10, x10, x9, lsl #4
	mov	x0, x10
	ldp	x29, x30, [sp], #64
	ret
	.size	extbig8, .-extbig8
	.section	.note.GNU-stack,"",@progbits
