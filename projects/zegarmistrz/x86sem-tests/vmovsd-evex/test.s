// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// EVEX VMOVSD/VMOVSS (scalar FP moves with EVEX write-masking). Every EVEX
// form of both mnemonics used to panic "unimplemented vmovsd (EVEX (phase
// 2: unsupported EVEX form))" -- hit by a gcc -march=native poly1305 guest
// whose scalar doubles got allocated to high xmm16-31 registers
// (onetimeauth_poly1305_53). Zen 5-probed ground truth this dir pins:
//
//   mem load (10/r): DEST[63:0] = m64 (k1[0]-controlled; merge keeps the
//     old low element, {z} zeroes it) and DEST[MAXVL-1:64] = 0
//     UNCONDITIONALLY -- merging masking does not preserve the old upper
//     half, unlike the packed ops (the dest is a scalar entity).
//   mem store (11/r; gas only accepts the 2-op spelling gcc emits):
//     m64[63:0] = the source's low element when k1[0]=1; NO memory access
//     at all when k1[0]=0 (masked-off prefill stays intact -- pinned by a
//     wider load-back).
//   reg 3-op: DEST[63:0] = SRC2 (the rm slot = the FIRST AT&T operand,
//     hardware-verified with distinct sources), DEST[127:64] =
//     SRC1[127:64] (vvvv, UNMASKED -- written even when k1[0]=0),
//     DEST[MAXVL-1:128] = 0.
//   VMOVSS is identical with elem = 4 (DEST[127:32] = SRC1[127:32]).
//
// The native oracle traces only ymm0-15, so every operation on a high
// register is followed by a vmovdqu copy into a low register; those copy
// instructions' trace lines pin the high-register state.

	.text
	.globl _start

	.macro prefill win
	vmovdqa64 dirty(%rip), %ymm3
	vmovdqu %ymm3, \win(%rip)
	vmovdqu %ymm3, 32+\win(%rip)
	.endm

_start:
	// ===== mem load: low and high register, upper half zeroes =====
	vmovdqa64 dirty(%rip), %xmm0
	vmovsd p2(%rip), %xmm0
	vmovdqa64 dirty(%rip), %xmm1
	vmovsd p2(%rip), %xmm23
	vmovdqu64 %xmm23, %xmm2
	vmovdqu64 %ymm23, winhi(%rip)
	vmovdqu winhi(%rip), %ymm2

	// ===== masked loads: merge k2=1, merge k2=0, zeroing k2=0 =====
	movq $1, %rax
	kmovq %rax, %k2
	vmovdqa64 dirty(%rip), %xmm24
	vmovsd p2(%rip), %xmm24{%k2}
	vmovdqu64 %xmm24, %xmm3
	xorq %rax, %rax
	kmovq %rax, %k2
	vmovdqa64 dirty(%rip), %xmm24
	vmovsd p2(%rip), %xmm24{%k2}
	vmovdqu64 %xmm24, %xmm4
	vmovdqa64 dirty(%rip), %xmm24
	vmovsd p2(%rip), %xmm24{%k2}{z}
	vmovdqu64 %xmm24, %xmm5
	vmovdqu64 %ymm24, winhi(%rip)
	vmovdqu winhi(%rip), %ymm5

	// ===== mem store: low/high regs, masked off and on =====
	prefill win
	vmovsd p2(%rip), %xmm20
	vmovsd %xmm20, win(%rip)
	vmovdqu win(%rip), %ymm8
	prefill win
	vmovsd %xmm23, win(%rip)
	vmovdqu win(%rip), %ymm9
	prefill win
	vmovsd %xmm20, win(%rip){%k2}
	vmovdqu win(%rip), %ymm10
	movq $1, %rax
	kmovq %rax, %k2
	prefill win
	vmovsd %xmm20, win(%rip){%k2}
	vmovdqu win(%rip), %ymm11

	// ===== reg 3-op: DEST low = SRC2 (first AT&T operand), high = SRC1 =====
	vmovdqa64 p1(%rip), %xmm16
	vmovdqa64 p2(%rip), %xmm17
	vmovdqa64 dirty(%rip), %ymm20
	vmovsd %xmm17, %xmm16, %xmm20
	vmovdqu64 %xmm20, %xmm6
	vmovdqu64 %ymm20, winhi(%rip)
	vmovdqu winhi(%rip), %ymm6
	vmovdqa64 dirty(%rip), %ymm21
	vmovsd %xmm16, %xmm17, %xmm21
	vmovdqu64 %xmm21, %xmm7
	// aliasing: all three the same register
	vmovsd %xmm16, %xmm16, %xmm16
	vmovdqu64 %xmm16, %xmm12
	// masked merge k2=0: old low survives, SRC1 high half still written
	xorq %rax, %rax
	kmovq %rax, %k2
	vmovdqa64 dirty(%rip), %xmm22
	vmovsd %xmm17, %xmm16, %xmm22{%k2}
	vmovdqu64 %xmm22, %xmm13
	// masked zeroing k2=0: low zeroed, SRC1 high half still written
	vmovdqa64 dirty(%rip), %xmm22
	vmovsd %xmm17, %xmm16, %xmm22{%k2}{z}
	vmovdqu64 %xmm22, %xmm14

	// ===== VMOVSS: elem = 4 (DEST[127:32] = SRC1[127:32]) =====
	vmovdqa64 dirty(%rip), %xmm0
	vmovss p2(%rip), %xmm0
	vmovsd p2(%rip), %xmm24
	vmovss %xmm24, win(%rip)
	vmovdqu win(%rip), %ymm8
	prefill win
	vmovss %xmm24, win(%rip){%k2}
	vmovdqu win(%rip), %ymm9
	vmovdqa64 dirty(%rip), %ymm21
	vmovss %xmm17, %xmm16, %xmm21
	vmovdqu64 %xmm21, %xmm15
	movq $1, %rax
	kmovq %rax, %k2
	vmovdqa64 dirty(%rip), %xmm22
	vmovss %xmm17, %xmm16, %xmm22{%k2}
	vmovdqu64 %xmm22, %xmm1

	movq $60, %rax
	xorq %rdi, %rdi
	syscall

	.section .rodata
	.p2align 6
	/* dirty destination pattern (64 bytes, lane-distinct) */
dirty:
	.quad 0x0a0a0a0a0a0a0a0a, 0x0b0b0b0b0b0b0b0b
	.quad 0x0c0c0c0c0c0c0c0c, 0x0d0d0d0d0d0d0d0d
	.quad 0x1a1a1a1a1a1a1a1a, 0x1b1b1b1b1b1b1b1b
	.quad 0x1c1c1c1c1c1c1c1c, 0x1d1d1d1d1d1d1d1d
	.p2align 6
	/* distinct qword sources for the 3-op operand-role probes */
p1:
	.quad 0x1122334455667788, 0x99aabbccddeeff00
	.quad 0x0011223344556677, 0x8899aabbccddeeff
	.quad 0x7766554433221100, 0xffeeddccbbaa9988
	.quad 0xabcdef0123456789, 0x0f1e2d3c4b5a6978
	.p2align 6
p2:
	.quad 0xcafebabef00dfeed, 0x0123456789abcdef
	.quad 0x5555555555555555, 0x6666666666666666
	.quad 0x7777777777777777, 0x8888888888888888
	.quad 0x9999999999999999, 0xaaaaaaaaaaaaaaaa

	.section .bss
	.p2align 6
win:	.space 64
	.p2align 6
winhi:	.space 64
	.section .note.GNU-stack,"",@progbits
