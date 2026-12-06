/* SVE/SVE2 known-answer tests, all with the SVE instructions spelled as
   HAND-ENCODED `.inst` words -- the exact emission shape of OpenSSL's arm64
   SVE perlasm (chacha-armv8-sve.pl, poly1305-armv9-sve2.pl). The sarcasm
   assembler decodes these words through arm64_dotinst's SVE groups and emits
   them verbatim. The z registers overlay v0-v31's low 128 bits (the tests
   move data through the v views and compute in the z views); the SVE
   load/store forms run the runtime (VL-scaled) bounds checks; the GPR forms
   (cntw/cntd/rdvl/addvl/incw scalar writes, dup/index/cpy sources, whilelo
   comparands) ride the ordinary register-web model:
   - sve_chacha_qr: the ChaCha20 quarter round via .inst add/xar on
     z-registers (a=x0's v0, b=v1, c=v2, d=v3), checked against C.
   - sve_probes: the arm64cpuid.pl probe forms -- eor z0.d / xar z0.d /
     cntb x0 / cntw x5 / incw / rdvl / addvl -- returning cntb+rdvl (the
     caller checks cntb*8 == rdvl and cntb == 4*cntw indirectly).
   - sve_ldst: ld1w/st1w (with and without a MUL VL displacement) through
     the checked-access machinery: 4 full vectors of copy per entry.
   - sve_permute: zip1/zip2/tbl on v0/v1, checked against C.
   - sve_umlalb: umlalb z20.d, z15.s, z0.s[2] (the poly1305 lazy-reduction
     widening multiply-accumulate with an element index), checked against C.
   - sve_uaddv_cpy_shrnb: the predicated merge (cpy), the cross-vector
     reduction (uaddv) and the narrowing shift (shrnb), checked against C. */

	.arch	armv8.2-a+sve2
	.text

// void sve_chacha_qr(unsigned int *io /* 16 words */)
	.globl	sve_chacha_qr
	.type	sve_chacha_qr, %function
sve_chacha_qr:                  ;! void(ptr)
	ldr	q0, [x0]
	ldr	q1, [x0, #16]
	ldr	q2, [x0, #32]
	ldr	q3, [x0, #48]
.inst	0x04a10000	// add z0.s, z0.s, z1.s
.inst	0x04703403	// xar z3.s, z3.s, z0.s, #16
.inst	0x04a30042	// add z2.s, z2.s, z3.s
.inst	0x046c3441	// xar z1.s, z1.s, z2.s, #20
.inst	0x04a10000	// add z0.s, z0.s, z1.s
.inst	0x04683403	// xar z3.s, z3.s, z0.s, #24
.inst	0x04a30042	// add z2.s, z2.s, z3.s
.inst	0x04673441	// xar z1.s, z1.s, z2.s, #25
	str	q0, [x0]
	str	q1, [x0, #16]
	str	q2, [x0, #32]
	str	q3, [x0, #48]
	ret
	.size	sve_chacha_qr, .-sve_chacha_qr

// unsigned sve_probes(void): returns 1 when the SVE scalar-probe forms are
// mutually consistent (cntb*8 == rdvl, cntb == 4*cntw, the incw'd cntw ==
// 2*cntw, rdvl+addvl-scaled == the sum), else 0.
	.globl	sve_probes
	.type	sve_probes, %function
sve_probes:                     ;! unsigned()
.inst	0x04a03000	// eor z0.d, z0.d, z0.d   (the armv8_sve_probe)
.inst	0x04a03400	// xar z0.d, z0.d, z0.d, #64 (the armv8_sve2_probe)
.inst	0x0420e3e0	// cntb x0
.inst	0x04a0e3e5	// cntw x5
.inst	0x04b0e3e5	// incw x5, ALL, MUL #1   (x5 = 2*cntw)
.inst	0x04bf5028	// rdvl x8, #1
.inst	0x04205021	// addvl x1, x0, #1       (x1 = cntb + VL bytes)
	lsl	x2, x5, #1		// x5 = 2*cntw, so x5*2 = 4*cntw
	cmp	x2, x0			// == cntb?
	b.ne	1f
	cmp	x0, x8			// cntb == rdvl?
	b.ne	1f
	lsl	x2, x0, #1		// 2*cntb
	cmp	x1, x2			// x1 = cntb+VLbytes = 2*cntb?
	b.ne	1f
	mov	x0, #1
	ret
1:	mov	x0, xzr
	ret
	.size	sve_probes, .-sve_probes

// void sve_ldst(unsigned *dst, const unsigned *src)
	.globl	sve_ldst
	.type	sve_ldst, %function
sve_ldst:                       ;! void(ptr, ptr)
.inst	0x2518e3e0	// ptrue p0.b
.inst	0xa540a020	// ld1w {z0.s}, p0/z, [x1]
.inst	0xe540e000	// st1w {z0.s}, p0, [x0]
.inst	0xa541a020	// ld1w {z0.s}, p0/z, [x1, #1, MUL VL]
.inst	0xe541e000	// st1w {z0.s}, p0, [x0, #1, MUL VL]
	ret
	.size	sve_ldst, .-sve_ldst

// void sve_permute(const unsigned *in /* 8 words */, unsigned *out /* 12 */)
// out[0..3] = zip1(v0,v1), out[4..7] = zip2(v0,v1), out[8..11] = tbl
	.globl	sve_permute
	.type	sve_permute, %function
sve_permute:                    ;! void(ptr, ptr)
	ldr	q0, [x0]
	ldr	q1, [x0, #16]
	ldr	q11, [x0]
	ldr	q12, [x0, #16]
	ldr	q31, [x0, #16]
.inst	0x05ac616a	// zip1 z10.s, z11.s, z12.s
.inst	0x05ac656d	// zip2 z13.s, z11.s, z12.s
.inst	0x053f3063	// tbl z3.b, {z3.b}, z31.b
	str	q10, [x1]
	str	q13, [x1, #16]
	str	q3, [x1, #32]
	ret
	.size	sve_permute, .-sve_permute

// void sve_umlalb(const unsigned *in /* 8 words */, unsigned long long *out)
// umlalb z20.d, z15.s, z0.s[2]: .d[j] += v15.S[j] * v0.S[2] (the .s element
// index 2 of v0), checked against C on the 128-bit v-view lanes.
	.globl	sve_umlalb
	.type	sve_umlalb, %function
sve_umlalb:                     ;! void(ptr, ptr)
	ldr	q0, [x0]
	ldr	q1, [x0, #16]
	ldr	q15, [x0]
.inst	0x04bf33ff	// eor z31.d, z31.d, z31.d
.inst	0x44f091f4	// umlalb z20.d, z15.s, z0.s[2]
	str	q20, [x1]
	ret
	.size	sve_umlalb, .-sve_umlalb

// void sve_uaddv_cpy_shrnb(const unsigned *in /* 8 words */, unsigned *out)
// out[0..1] = uaddv d19 (the sum of the active .s elements of v19 over the
// ptrue'd p2); out[2..5] = shrnb z30.s, z21.d, #26 (the .s result of
// narrowing the .d view of v21 right by 26).
	.globl	sve_uaddv_cpy_shrnb
	.type	sve_uaddv_cpy_shrnb, %function
sve_uaddv_cpy_shrnb:            ;! void(ptr, ptr)
	ldr	q19, [x0]
	ldr	q21, [x0, #16]
.inst	0x2598e3e2	// ptrue p2.s
.inst	0x25af1fe1	// whilelo p1.s, xzr, x15
.inst	0x05a8a540	// cpy z0.s, p1/m, w10
.inst	0x04c12a73	// uaddv d19, p2, z19.d
.inst	0x456612be	// shrnb z30.s, z21.d, #26
	str	d19, [x1]
	str	q30, [x1, #8]
	ret
	.size	sve_uaddv_cpy_shrnb, .-sve_uaddv_cpy_shrnb
