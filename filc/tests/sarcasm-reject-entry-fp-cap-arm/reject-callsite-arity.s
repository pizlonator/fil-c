// Entry-signature FP-argument cap, arm64 edition. This test pins the ENTRY FP cap
// (the directory was renamed from sarcasm-reject-callsite-arity-arm: the input is an
// entry signature with 9 doubles, not a callsite — the callsite FP cap is covered by
// sarcasm-reject-callsite-arity-arm-call). GPR argument words are not capped at
// marshalling time (words beyond the sixth dense register marshal through the stack
// in both directions; signatures are only bounded by the signature-number encoding —
// see DESIGN.md), but FP arguments pass in the v registers v0..v7, so at most 8 of
// them are allowed. A 9-double signature trips the shared cap at the function label:
// "function 'g': >8 floating-point arguments not yet supported (this signature
// needs 9)".
	.text
	.global	g
	.type	g, %function
g:                              ;! long(ptr, double, double, double, double, double, double, double, double, double)
	stp	x29, x30, [sp, -16]!
	mov	x29, sp
	bl	callee          ;! long(ptr)
	ldp	x29, x30, [sp], 16
	ret
	.size	g, .-g
