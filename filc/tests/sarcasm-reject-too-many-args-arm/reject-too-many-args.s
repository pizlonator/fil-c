// Entry-signature FP-argument cap, arm64 edition. GPR argument words no longer have
// an arity limit (words beyond the sixth dense register marshal through the stack in
// both directions), but FP arguments still pass in the v registers v0..v7, so at most
// 8 of them are allowed. A 9-double signature trips the shared cap at the function
// label: "function 'f': >8 floating-point arguments not yet supported (this
// signature needs 9)".
	.text
	.global	f
	.type	f, %function
f:                              ;! void(double, double, double, double, double, double, double, double, double)
	ret
	.size	f, .-f
