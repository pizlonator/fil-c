# Coverage test for the >6-word arm64 callsite-resolver thunk (pizlonatedFI<sig>_<name>):
# both callers place AAPCS arguments 1..8 in x0..x7 and argument 9 at [sp, #frameSize]
# (its incoming AAPCS stack-argument slot, which the frame pass redirects to a virtual
# argument-slot web fed from the incoming fast-CC words) and forward it as their own
# outgoing word 0:
#   - callbig8 declares extbig8's REAL signature, so its resolver takes the FAST
#     path: the register-resident dense words are restored from the hold pool and
#     the stack-resident words flow through IN PLACE (the tail call restores sp to
#     the thunk's entry sp with the incoming words above it — exactly where the
#     canonical fast entrypoint expects them).
#   - callbig9 declares a WIDER signature (a 10th long argument), so the resolver
#     misses the signature check and takes the GENERIC path: every dense word is
#     marshalled into my_thread's CC buffer (the stack-resident ones read back from
#     above the thunk's frame), and the callee's own 2ET generic thunk rebuilds the
#     outgoing window — the FIP then sees the same nine argument values.
	.text
	.globl	callbig8
	.type	callbig8, %function
callbig8:                       ;! long(ptr, ptr, ptr, ptr, ptr, long, long, long, long)
	stp	x29, x30, [sp, #-96]!
	mov	x29, sp
	ldr	x9, [sp, #96]
	str	x9, [sp]
	bl	extbig8         ;! long(ptr, ptr, ptr, ptr, ptr, long, long, long, long)
	ldp	x29, x30, [sp], #96
	ret
	.size	callbig8, .-callbig8
	.globl	callbig9
	.type	callbig9, %function
callbig9:                       ;! long(ptr, ptr, ptr, ptr, ptr, long, long, long, long, long)
	stp	x29, x30, [sp, #-96]!
	mov	x29, sp
	ldr	x9, [sp, #96]
	str	x9, [sp]
	str	xzr, [sp, #8]
	bl	extbig8         ;! long(ptr, ptr, ptr, ptr, ptr, long, long, long, long, long)
	ldp	x29, x30, [sp], #96
	ret
	.size	callbig9, .-callbig9
	.section	.note.GNU-stack,"",@progbits
