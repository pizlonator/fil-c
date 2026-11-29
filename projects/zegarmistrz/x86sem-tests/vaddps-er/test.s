.text
.globl _start

// VADDPS-ER: the EVEX {er} embedded-rounding forms of the float add/sub/mul
// family -- the packed EVEX.512 reg-reg encodings (B=1; the L'L bits are the
// RC: 00=RNE 01=RD 10=RU 11=RZ, and the ER encodings are ALWAYS 512-bit:
// L'L is the RC, not the vector length) and the scalar B=1 forms
// ({rn-sae}/{rd-sae}/{ru-sae}/{rz-sae} on vaddss/vsubss/vmulss, which are
// embedded ROUNDING too, not mere SAE: all four L'L encodings execute) --
// plus the MXCSR.RC interaction: a plain B=0 form rounds per MXCSR.RC (an
// ldmxcsr'd RC is honored) while an ER form overrides it.
//
// The emulator brackets the host arithmetic in fesetround() for the ER
// forms and honors the modeled MXCSR.RC for the plain forms; this corpus
// pins both against real hardware.  The native oracle traces only the LOW
// 256 bits of each ymm slot (the zmm uppers are pinned zero in its
// records), so every rounding-sensitive input pair sits in the LOW lanes
// (0..7) of the zmm operands and lanes 8..15 of BOTH tables are zero --
// the untraceable uppers then add/mul/sub to exact +0 in every RC mode,
// which matches the pinned zeros on both sides.  The scalar forms are
// 128-bit and fully traceable.  The pairs: exact halfway ties
// (1.0 + 2^-24, (1+2^-23) + 2^-24, 1.5 * (1+2^-23)), off-tie 0.75-ulp
// fractions, the negative-side mirrors (where RD/RZ and RNE/RU split), and
// the x + (-x) exact-cancellation pair (RD gives -0; RNE/RU/RZ give +0).

_start:
	leaq fdata(%rip), %rax

	// zmm-role registers: src1 = A(i) lanes 0..7, src2 = B(i) lanes 0..7
	vmovups (%rax), %zmm1
	vmovups 64(%rax), %zmm2

	// ===== packed ER: vaddps zmm, all four RC modes =====
	vaddps {rn-sae}, %zmm2, %zmm1, %zmm4
	vaddps {rd-sae}, %zmm2, %zmm1, %zmm5
	vaddps {ru-sae}, %zmm2, %zmm1, %zmm6
	vaddps {rz-sae}, %zmm2, %zmm1, %zmm7
	// dest == src1 aliasing (RU)
	vaddps {ru-sae}, %zmm2, %zmm1, %zmm1
	vmovaps %zmm1, %zmm8
	vmovups (%rax), %zmm1                  /* restore src1 */
	// masked ER: {k2}{z} with k2 = 0x33 (lanes 0,1,4,5 written)
	movq $0x33, %rdx
	kmovq %rdx, %k2
	vaddps {rd-sae}, %zmm2, %zmm1, %zmm9{%k2}{z}
	// ===== packed ER: vsubps + vmulps =====
	vsubps {rn-sae}, %zmm2, %zmm1, %zmm10
	vsubps {ru-sae}, %zmm2, %zmm1, %zmm11
	vmulps {rd-sae}, %zmm2, %zmm1, %zmm12
	vmulps {rz-sae}, %zmm2, %zmm1, %zmm13

	// ===== scalar ER: vaddss in all four RC modes =====
	// (A0, B0) = (1.0, 2^-24): the exact halfway tie, positive side.
	vmovups (%rax), %xmm1                  /* xmm1 lane 0 = A0 = 1.0 */
	vmovups 64(%rax), %xmm2                /* xmm2 lane 0 = B0 = 2^-24 */
	vaddss {rn-sae}, %xmm2, %xmm1, %xmm4
	vaddss {rd-sae}, %xmm2, %xmm1, %xmm5
	vaddss {ru-sae}, %xmm2, %xmm1, %xmm6
	vaddss {rz-sae}, %xmm2, %xmm1, %xmm7
	// vsubss in the two modes that split on the tie (RD reaches
	// 1 - 2^-23, RU reaches 1.0): A0 - B0.
	vsubss {rd-sae}, %xmm2, %xmm1, %xmm8
	vsubss {ru-sae}, %xmm2, %xmm1, %xmm9
	// vmulss on (A6, B6) = (1.5, 1+2^-23): the exact halfway tie one
	// ulp above 1.5, where RNE rounds up to even and RD/RZ round down.
	vmovups 24(%rax), %xmm1                /* xmm1 lane 0 = A6 = 1.5 */
	vmovups 88(%rax), %xmm2                /* xmm2 lane 0 = B6 = 1+2^-23 */
	vmulss {rn-sae}, %xmm2, %xmm1, %xmm10
	vmulss {rd-sae}, %xmm2, %xmm1, %xmm11

	// ===== MXCSR.RC interaction =====
	// The stack slot holds the loaded value (constants, so the MXCSR
	// exception-flag history cannot leak into the compared flags through
	// a derived stmxcsr value).  leaq adjusts rsp: no flag-bearing rsp
	// arithmetic (the two oracles run different stacks).
	leaq -16(%rsp), %rsp
	movl $0x3f80, (%rsp)                   /* MXCSR with RC = 01 (RD) */
	ldmxcsr (%rsp)
	vaddps %zmm2, %zmm1, %zmm14            /* plain B=0: RC=RD honored */
	vaddps {ru-sae}, %zmm2, %zmm1, %zmm15  /* ER overrides MXCSR.RC -> RU */
	movl $0x1f80, (%rsp)                   /* restore the reset MXCSR */
	ldmxcsr (%rsp)
	leaq 16(%rsp), %rsp

	nop

/* --- zegarmistrz harness epilogue (not part of the original test) --- */
movq $60, %rax
xorq %rdi, %rdi
syscall

	.section .rodata
	.p2align 5
	/* A(i): rounding-sensitive partners in the low lanes.  Lanes 8..15
	   are ZERO: the native oracle pins the zmm uppers (q7..q4) out of
	   the trace, so every untraceable lane pair must add/mul/sub to
	   zero for the whole 512-bit slot to match (0+0, 0-0, 0*0 are all
	   exact +0 in every RC mode). */
fdata:
	.long 0x3f800000                  /* A0: 1.0 */
	.long 0x3f800000                  /* A1: 1.0 */
	.long 0x3f800001                  /* A2: 1+2^-23 (odd mantissa) */
	.long 0xbf800000                  /* A3: -1.0 */
	.long 0xbf800000                  /* A4: -1.0 */
	.long 0x3f800000                  /* A5: 1.0 (cancellation partner) */
	.long 0x3fc00000                  /* A6: 1.5 (mul tie partner) */
	.long 0x40200000                  /* A7: 2.5 (RC-invariant control) */
	.long 0x00000000, 0x00000000, 0x00000000, 0x00000000
	.long 0x00000000, 0x00000000, 0x00000000, 0x00000000
	/* B(i): chosen so every RC mode diverges somewhere in lanes 0..7 */
	.long 0x33800000                  /* B0: 2^-24 (A0+B0 ties at 1.0) */
	.long 0x33c00000                  /* B1: 1.5*2^-24 (0.75 ulp, off-tie) */
	.long 0x33800000                  /* B2: 2^-24 (A2+B2 ties above 1) */
	.long 0xb3800000                  /* B3: -2^-24 (tie, negative side) */
	.long 0xb3c00000                  /* B4: -1.5*2^-24 (off-tie, negative) */
	.long 0xbf800000                  /* B5: -1.0 (A5+B5 -> RD -0) */
	.long 0x3f800001                  /* B6: 1+2^-23 (mul tie partner) */
	.long 0x40900000                  /* B7: 4.5 */
	.long 0x00000000, 0x00000000, 0x00000000, 0x00000000
	.long 0x00000000, 0x00000000, 0x00000000, 0x00000000