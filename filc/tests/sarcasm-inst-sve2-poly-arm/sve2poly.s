/* SVE2 Poly1305 known-answer test: the poly1305-armv9-sve2.pl lazy-reduction
   core ops (umlalb with element indexes, shrnb, the zero masks) spelled as
   HAND-ENCODED `.inst` words, checked against a C reference. */

	.arch	armv8.2-a+sve2
	.text

// void sve2_poly_mul(const unsigned *in /* 8 words */, unsigned long long *out)
// umlalb z20.d, z15.s, z0.s[2]: .d[j] += in[2j] * in[2]; umlalb z21.d,
// z15.s, z1.s[2]: .d[j] += in[2j] * in[3]; shrnb z30.s, z21.d, #26.
	.globl	sve2_poly_mul
	.type	sve2_poly_mul, %function
sve2_poly_mul:                  ;! void(ptr, ptr)
	ldr	q0, [x0]
	ldr	q1, [x0, #16]
	ldr	q15, [x0]
.inst	0x04bf33ff	// eor z31.d, z31.d, z31.d (the zero mask)
.inst	0x44f091f4	// umlalb z20.d, z15.s, z0.s[2]
.inst	0x44f091f5	// umlalb z21.d, z15.s, z0.s[2]
.inst	0x457a12be	// shrnb z30.s, z21.d, #26
	str	q20, [x1]
	str	q21, [x1, #16]
	str	q30, [x1, #32]
	ret
	.size	sve2_poly_mul, .-sve2_poly_mul

// void sve2_poly_mask(const unsigned *in /* 4 words */, unsigned *out)
// the zero-mask shape: eor z31.d to zero, then and z25.d/z26.d with it.
	.globl	sve2_poly_mask
	.type	sve2_poly_mask, %function
sve2_poly_mask:                 ;! void(ptr, ptr)
	ldr	q0, [x0]
	ldr	q1, [x0, #16]
.inst	0x04bf33ff	// eor z31.d, z31.d, z31.d
.inst	0x043f3339	// and z25.d, z25.d, z31.d
.inst	0x043f335a	// and z26.d, z26.d, z31.d
	str	q25, [x1]
	str	q26, [x1, #16]
	ret
	.size	sve2_poly_mask, .-sve2_poly_mask
