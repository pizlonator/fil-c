 .text
.globl _start

// VMULPD: EVEX packed double multiply: 128/256-bit reg-reg, {k} merge and {k}{z}
// (masks in k2, not the default k1), memory-source, embedded-broadcast
// {1to2}/{bc256} forms, plus the VEX.256 3-operand counterparts so both
// encodings stay pinned.  (EVEX.512 is not exercised: the native oracle
// traces only the low 256 bits of each ymm slot, like vpermt2w/.)
//
// The data tables carry lane-distinct values including specials (QNaN with
// distinct payloads/signs, SNaN, +-inf, +-0, denormals) and an
// opposite-sign-equal pair (1.0 + -1.0 -> +0) so the NaN/zero delivery rules
// are visible in the whole-state trace.

_start:
	leaq fdata(%rip), %rax

	/* src1 = A(i), src2 = B(i), dirty prefill pattern */
	vmovdqu (%rax), %ymm1
	vmovdqu 32(%rax), %ymm2
	vmovdqu 64(%rax), %ymm3

	/* ===== EVEX.128 reg-reg (dest != srcs) ===== */
	vmulpd %xmm2, %xmm1, %xmm4
	/* dest == src1 aliasing */
	vmulpd %xmm2, %xmm1, %xmm1
	vmovdqu %xmm1, %xmm5
	vmovdqu (%rax), %xmm1            /* restore src1 */

	/* ===== EVEX.128 masked merge: k2=0x0C -> lanes 2,3 written ===== */
	movq $0x0c, %rdx
	kmovq %rdx, %k2
	vmovdqu 64(%rax), %xmm6          /* old dest = dirty pattern */
	vmulpd %xmm2, %xmm1, %xmm6{%k2}
	vmovdqu %xmm6, %xmm7
	/* ===== EVEX.128 masked zeroing ===== */
	vmulpd %xmm2, %xmm1, %xmm6{%k2}{z}
	vmovdqu %xmm6, %xmm8
	/* ===== EVEX.128 all-zero mask: merge keeps dest, {z} zeroes ===== */
	xorq %rdx, %rdx
	kmovq %rdx, %k2
	vmovdqu 64(%rax), %xmm6
	vmulpd %xmm2, %xmm1, %xmm6{%k2}
	vmovdqu %xmm6, %xmm9
	vmulpd %xmm2, %xmm1, %xmm6{%k2}{z}
	vmovdqu %xmm6, %xmm10

	/* ===== EVEX.128 memory source ===== */
	leaq fdata(%rip), %rax
	addq $64, %rax                   /* the dirty-pattern table */
	vmovdqu (%rax), %xmm1           /* src1 from memory */
	leaq fdata(%rip), %rcx
	vmulpd (%rcx), %xmm1, %xmm11       /* src2 = B(0..N) from memory */
	vmovdqu (%rax), %xmm1

	/* ===== EVEX.128 embedded broadcast {1to2} ===== */
	vmulpd 8(%rcx){1to2}, %xmm1, %xmm12
	/* masked broadcast */
	movq $0xaa, %rdx
	kmovq %rdx, %k2
	vmulpd (%rcx){1to2}, %xmm1, %xmm13{%k2}
	/* ===== EVEX.256 reg-reg + masks ===== */
	vmovdqu (%rax), %ymm1
	leaq fdata(%rip), %rcx
	vmovdqu (%rcx), %ymm2
	movq $0x00f0, %rdx
	kmovq %rdx, %k2
	vmulpd %ymm2, %ymm1, %ymm4
	vmulpd %ymm2, %ymm1, %ymm5{%k2}
	vmulpd %ymm2, %ymm1, %ymm6{%k2}{z}
	/* EVEX.256 memory + broadcast {1to4} */
	vmulpd (%rcx), %ymm1, %ymm7
	vmulpd (%rcx){1to4}, %ymm1, %ymm8
	/* ===== VEX.256 counterparts ===== */
	vmulpd %ymm2, %ymm1, %ymm9
	vmulpd (%rcx), %ymm1, %ymm10

	nop

/* --- zegarmistrz harness epilogue (not part of the original test) --- */
movq $60, %rax
xorq %rdi, %rdi
syscall

	.section .rodata
	.p2align 5
	/* A(i): lane-distinct, with specials in the low lanes */
fdata:
	.quad 0x3ff8000000000000          /* A0: 1.5 */
	.quad 0x7ff80123456789ab          /* A1: QNaN, payload 0x0123456789ab */
	.quad 0x3ff0000000000000          /* A2: 1.0 */
	.quad 0x7ff00123456789ab          /* A3: SNaN */
	.quad 0x4004000000000000          /* A4: 2.5 */
	.quad 0xfff0000000000000          /* A5: -inf */
	.quad 0x400c000000000000          /* A6: 3.5 */
	.quad 0x0000000000000003          /* A7: denormal */
	/* B(i): partners chosen to exercise NaN-first-wins, inf, +-0, denormal */
	.quad 0x7ff8fedcba987654          /* B0: QNaN, payload/sign distinct */
	.quad 0x3ff4000000000000          /* B1: 1.25 */
	.quad 0xbff0000000000000          /* B2: -1.0 (A2+B2 = +0) */
	.quad 0x7ff8000000000000          /* B3: plain QNaN */
	.quad 0xfff8000000000000          /* B4: QNaN negative */
	.quad 0x7ff0000000000000          /* B5: +inf (A5+B5: -inf + +inf) */
	.quad 0x0000000000000000          /* B6: +0 */
	.quad 0x4012000000000000          /* B7: 4.5 */
	/* dirty destination pattern (64 bytes) */
	.long 0xaaaaaaaa, 0xaaaaaaab, 0xaaaaaaac, 0xaaaaaaad
	.long 0xaaaaaaae, 0xaaaaaaaf, 0xaaaaaab0, 0xaaaaaab1
	.long 0xaaaaaab2, 0xaaaaaab3, 0xaaaaaab4, 0xaaaaaab5
	.long 0xaaaaaab6, 0xaaaaaab7, 0xaaaaaab8, 0xaaaaaab9
