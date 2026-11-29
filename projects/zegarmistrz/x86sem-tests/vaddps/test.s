 .text
.globl _start

// VADDPS: EVEX packed float add -- 128/256-bit reg-reg, {k} merge and {k}{z}
// (masks in k2/k3, not the default k1), memory-source, embedded-broadcast
// {1to4}/{1to8} forms, plus the VEX.256 3-operand counterparts so both
// encodings stay pinned.  (EVEX.512 is not exercised: the native oracle
// traces only the low 256 bits of each ymm slot, like vpermt2w/.)
//
// The data tables carry lane-distinct values including specials (QNaN with
// distinct payloads/signs, SNaN, +-inf, +-0, denormals) and an
// opposite-sign-equal pair (x + (-x) -> +0) so the NaN/zero delivery rules
// are visible in the whole-state trace.

_start:
	leaq fdata(%rip), %rax

	// zmm-role registers (used as ymm/xmm): src1 = lanes 0..7 = A(i)
	vmovups (%rax), %ymm1
	vmovups 32(%rax), %ymm2          /* src2 = B(i) */
	vmovups 64(%rax), %ymm3          /* dirty pattern for dest prefill */

	// ===== EVEX.128 reg-reg (dest != srcs) =====
	vaddps %xmm2, %xmm1, %xmm4
	// dest == src1 aliasing
	vaddps %xmm2, %xmm1, %xmm1
	vmovdqu %xmm1, %xmm5
	vmovups (%rax), %xmm1            /* restore src1 */

	// ===== EVEX.128 masked merge: k2=0x0C -> lanes 2,3 written =====
	movq $0x0c, %rdx
	kmovq %rdx, %k2
	vmovups 64(%rax), %xmm6          /* old dest = dirty pattern */
	vaddps %xmm2, %xmm1, %xmm6{%k2}
	vmovdqu %xmm6, %xmm7
	// ===== EVEX.128 masked zeroing =====
	vaddps %xmm2, %xmm1, %xmm6{%k2}{z}
	vmovdqu %xmm6, %xmm8
	// ===== EVEX.128 all-zero mask: merge keeps dest, {z} zeroes =====
	xorq %rdx, %rdx
	kmovq %rdx, %k2
	vmovups 64(%rax), %xmm6
	vaddps %xmm2, %xmm1, %xmm6{%k2}
	vmovdqu %xmm6, %xmm9
	vaddps %xmm2, %xmm1, %xmm6{%k2}{z}
	vmovdqu %xmm6, %xmm10

	// ===== EVEX.128 memory source =====
	leaq fdata(%rip), %rax
	addq $64, %rax                   /* the dirty-pattern table */
	vmovups (%rax), %xmm1            /* src1 from memory */
	leaq fdata(%rip), %rcx
	vaddps (%rcx), %xmm1, %xmm11     /* src2 = B(0..3) from memory */
	vmovups (%rax), %xmm1

	// ===== EVEX.128 embedded broadcast {1to4} =====
	vaddps 4(%rcx){1to4}, %xmm1, %xmm12
	// masked broadcast
	movq $0xaa, %rdx
	kmovq %rdx, %k2
	vaddps (%rcx){1to4}, %xmm1, %xmm13{%k2}
	// ===== EVEX.256 reg-reg + masks =====
	vmovups (%rax), %ymm1
	leaq fdata(%rip), %rcx
	vmovups (%rcx), %ymm2
	movq $0x00f0, %rdx
	kmovq %rdx, %k2
	vaddps %ymm2, %ymm1, %ymm4
	vaddps %ymm2, %ymm1, %ymm5{%k2}
	vaddps %ymm2, %ymm1, %ymm6{%k2}{z}
	// EVEX.256 memory + broadcast {1to8}
	vaddps (%rcx), %ymm1, %ymm7
	vaddps (%rcx){1to8}, %ymm1, %ymm8
	// ===== VEX.256 counterparts =====
	vaddps %ymm2, %ymm1, %ymm9
	vaddps (%rcx), %ymm1, %ymm10

	nop

/* --- zegarmistrz harness epilogue (not part of the original test) --- */
movq $60, %rax
xorq %rdi, %rdi
syscall

	.section .rodata
	.p2align 5
	/* A(i): lane-distinct, with specials in the low lanes */
fdata:
	.long 0x3fc00000                  /* A0: 1.5 */
	.long 0x7fc01234                  /* A1: QNaN, payload 0x1234 */
	.long 0x3f800000                  /* A2: 1.0 */
	.long 0x7f801234                  /* A3: SNaN */
	.long 0x40200000                  /* A4: 2.5 */
	.long 0xff800000                  /* A5: -inf */
	.long 0x40600000                  /* A6: 3.5 */
	.long 0x00000003                  /* A7: denormal */
	/* B(i): partners chosen to exercise NaN-first-wins, inf, +-0, denormal */
	.long 0x7fc05678                  /* B0: QNaN, payload 0x5678 */
	.long 0x3fa00000                  /* B1: 1.25 */
	.long 0xbf800000                  /* B2: -1.0 (A2+B2 = +0) */
	.long 0x7fc00000                  /* B3: plain QNaN */
	.long 0xffc00000                  /* B4: QNaN negative */
	.long 0x7f800000                  /* B5: +inf (A5+B5: -inf + +inf) */
	.long 0x00000000                  /* B6: +0 */
	.long 0x40900000                  /* B7: 4.5 */
	/* dirty destination pattern (64 bytes) */
	.long 0xaaaaaaaa, 0xaaaaaaab, 0xaaaaaaac, 0xaaaaaaad
	.long 0xaaaaaaae, 0xaaaaaaaf, 0xaaaaaab0, 0xaaaaaab1
	.long 0xaaaaaab2, 0xaaaaaab3, 0xaaaaaab4, 0xaaaaaab5
	.long 0xaaaaaab6, 0xaaaaaab7, 0xaaaaaab8, 0xaaaaaab9
