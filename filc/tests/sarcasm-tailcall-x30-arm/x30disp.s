	.text
	.globl	x30_disp
	.type	x30_disp, %function
x30_disp:                       ;! long(long,long)
	// The dispatch path CLOBBERS x30 (a bl to a leaf helper) right before the
	// cross-function branch: a literal hardware tail branch would make the
	// callee's epilogue return into the leaf's aftermath (the saved x30 is the
	// bl's return address, not the dispatcher's caller's). The sarcasm model
	// never consumes the branch-point x30: the converted bl carries its own
	// return address and the synthetic epilogue's ret reads the entry x30 the
	// function's own frame saved. The dispatcher must return to ITS caller on
	// both paths, and the variant sees the argument webs (x0 = the leaf's
	// result, x1 = mode).
	cbz	x1, 1f
	bl	x30_clobber		;! long(long)
	b	x30_variant
1:
	add	x0, x0, x0
	ret
	.size	x30_disp, .-x30_disp
	.type	x30_clobber, %function
x30_clobber:                    ;! long(long)
	// a leaf that runs and returns INTO x30_disp (writing its return address
	// into x30 on the way)
	add	x0, x0, #1
	ret
	.size	x30_clobber, .-x30_clobber
	.type	x30_variant, %function
x30_variant:                    ;! long(long,long)
	// the tail-called body: (the leaf's result) * 6 + mode. With v=21:
	// x0 = 22, x1 = 1 -> 133.
	add	x0, x0, x0          // x0 * 2
	add	x0, x0, x0, lsl #1  // * 6
	add	x0, x0, x1          // + mode
	ret
	.size	x30_variant, .-x30_variant
	.section	.note.GNU-stack,"",@progbits
