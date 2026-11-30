// Callsite-signature FP-argument cap, arm64 edition. The callsite marshals every
// GPR argument word beyond the six dense registers (x2..x7) into the outgoing
// stack-arg window, so an integer-class call is no longer bounded — but float/double
// arguments pass in v0..v7, so a call declaring more than 8 of them is still
// rejected at the call: "call to 'callee': >8 floating-point arguments not yet
// supported (this call's signature needs 9)".
	.text
	.global	g
	.type	g, %function
g:                              ;! long(ptr)
	stp	x29, x30, [sp, -16]!
	mov	x29, sp
	bl	callee          ;! long(double, double, double, double, double, double, double, double, double)
	ldp	x29, x30, [sp], 16
	ret
	.size	g, .-g
