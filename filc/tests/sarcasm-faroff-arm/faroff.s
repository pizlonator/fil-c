/* Far memory-operand offsets (issue #389): the scaled load/store forms reach
   past the 0..4095 imm12 of `add`, so the bounds-check address must be
   materialized with a split immediate (`add xD, xB, #hi, lsl #12` followed by
   `add xD, xD, #lo`) or the rewritten file fails to assemble with "immediate
   out of range". Covers the issue's exact shape (q @ 4112), the scaled
   ceilings (q 4095*16 = 65520, d 4095*8 = 32760, w 4095*4 = 16380), the imm12
   boundary (4095 plain via the byte form, whose scale-1 offset fills imm12
   exactly / 4096 folded for the x form), the unscaled negative form, and a
   far store. Note the positive scaled offsets must be multiples of the access
   size (4095 is only expressible for the byte form; gas does not fold positive
   ldr offsets into ldur). */
	.text
	.globl	load_far
	.type	load_far, %function
load_far:                       ;! void(ptr, ptr)
	ldr	q0, [x1, #4112]
	str	q0, [x0]
	ret
	.size	load_far, .-load_far
	.globl	load_qmax
	.type	load_qmax, %function
load_qmax:                      ;! void(ptr, ptr)
	ldr	q0, [x1, #65520]
	str	q0, [x0]
	ret
	.size	load_qmax, .-load_qmax
	.globl	load_dmax
	.type	load_dmax, %function
load_dmax:                      ;! void(ptr, ptr)
	ldr	d0, [x1, #32760]
	str	d0, [x0]
	ret
	.size	load_dmax, .-load_dmax
	.globl	load_wmax
	.type	load_wmax, %function
load_wmax:                      ;! void(ptr, ptr)
	ldr	w2, [x1, #16380]
	str	w2, [x0]
	ret
	.size	load_wmax, .-load_wmax
	.globl	load_4095
	.type	load_4095, %function
load_4095:                      ;! void(ptr, ptr)
	ldrb	w2, [x1, #4095]
	strb	w2, [x0]
	ret
	.size	load_4095, .-load_4095
	.globl	load_4096
	.type	load_4096, %function
load_4096:                      ;! void(ptr, ptr)
	ldr	x2, [x1, #4096]
	str	x2, [x0]
	ret
	.size	load_4096, .-load_4096
	.globl	load_neg8
	.type	load_neg8, %function
load_neg8:                      ;! void(ptr, ptr)
	ldr	x2, [x1, #-8]
	str	x2, [x0]
	ret
	.size	load_neg8, .-load_neg8
	.globl	store_far
	.type	store_far, %function
store_far:                      ;! void(ptr)
	mov	x1, #0x1234
	movk	x1, #0x5678, lsl 16
	movk	x1, #0x90ab, lsl 32
	movk	x1, #0xcdef, lsl 48
	str	x1, [x0, #4112]
	ret
	.size	store_far, .-store_far
	.section	.note.GNU-stack,"",@progbits
