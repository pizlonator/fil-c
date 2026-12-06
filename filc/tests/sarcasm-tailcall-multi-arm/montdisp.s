/* The bn_mul_mont dispatch family: the cbz / b.hs / tst+b.eq / b cross-function
   dispatch forms, from one signatured dispatcher to three signatured variant
   bodies. The conditions test num (the value argument), like armv8-mont's
   tst/compares test $num. */
	.text
	.globl	mont_disp
	.type	mont_disp, %function
mont_disp:                      ;! long(ptr,ptr,ptr,ptr,ptr,size_t)
	cbz	x5, 1f
	cmp	x5, #7
	b.hs	mont_neon8
	tst	x5, #1
	b.eq	mont_sqr8
	b	mont_odd
1:
	// the scalar fall-through: *rp + *ap + *np + *n0 + *bp + num
	ldr	x9, [x0]
	ldr	x10, [x1]
	add	x9, x9, x10
	ldr	x10, [x2]
	add	x9, x9, x10
	ldr	x10, [x3]
	add	x9, x9, x10
	ldr	x10, [x4]
	add	x0, x9, x10
	add	x0, x0, x5
	ret
	.size	mont_disp, .-mont_disp
	.type	mont_neon8, %function
mont_neon8:                     ;! long(ptr,ptr,ptr,ptr,ptr,size_t)
	// (a+b)*b + n + num  (the variant reads the dispatcher's webs directly)
	ldr	x9, [x0]
	ldr	x10, [x1]
	add	x9, x9, x10
	mul	x0, x9, x10
	ldr	x9, [x2]
	add	x0, x0, x9
	add	x0, x0, x5
	ret
	.size	mont_neon8, .-mont_neon8
	.type	mont_sqr8, %function
mont_sqr8:                      ;! long(ptr,ptr,ptr,ptr,ptr,size_t)
.Lsqr8_alias:
	// a*a*2 + n + num
	ldr	x9, [x0]
	mul	x0, x9, x9
	add	x0, x0, x0
	ldr	x9, [x2]
	add	x0, x0, x9
	add	x0, x0, x5
	ret
	.size	mont_sqr8, .-mont_sqr8
	.type	mont_odd, %function
mont_odd:                       ;! long(ptr,ptr,ptr,ptr,ptr,size_t)
	// *np*8 + num + 3
	ldr	x9, [x2]
	add	x0, x9, x9
	add	x0, x0, x0
	add	x0, x0, x0
	add	x0, x0, x5
	add	x0, x0, #3
	ret
	.size	mont_odd, .-mont_odd
	.section	.note.GNU-stack,"",@progbits
