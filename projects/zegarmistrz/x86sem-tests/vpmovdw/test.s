// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// VPMOV* EVEX down-converts (VPMOVDW/VPMOVDB/VPMOVWB/VPMOVQD,
// VPMOVSQD/VPMOVUSWB) at 128/256 bits: memory-store extents, saturation
// edges, register-dest zeroing, {k} store masking, and the vector->mask
// (b2m/w2m/d2m/q2m) sign-bit extraction.
//
// Hardware ground truth this dir pins (Zen 5 probes, 2026-11-28): every
// memory-form down-convert stores EXACTLY its architectural extent (half
// the source register size for the 2:1 converts), and the bytes past that
// are UNTOUCHED -- the emulator used to paste the source register image's
// zeros/garbage past the correct bytes, silently, for every memory-form
// down-convert (found by a gcc -march=native differential sweep of the
// supercop encode_*/ cores: gcc's AVX-512 codegen ends NTT blocks with
// vpmovdw stores). VPMOVSQD saturates signed (negative overflow ->
// 0x80000000; the emulator clamped EVERY overflow to +0x7fffffff because
// the int32 low bound was written as the positive constant 0x80000000LL).
// VPMOVUSWB saturates UNSIGNED with an UNSIGNED source (0x8000 -> 0xff;
// the emulator sign-tested the source and wrote 0). VPMOVWB truncates
// despite its WB naming. Register dests get the converted bytes and zero
// everything above them. {k} on a memory store selects whole elements;
// masked-off bytes stay untouched ({k}{z} is not encodable for memory
// dests -- gas rejects it, EVEX.z is reserved with a memory destination).
// vpmovb2m/w2m/d2m/q2m extract each element's MSB (sign bits), not an
// !=0 test -- the emulator used to set a bit for any nonzero element.
//
// The trace comparator sees only registers, so every memory store is
// followed by a load-back WIDER than the architectural extent: the
// untouched prefill bytes past the store pin the store size in the trace.
// EVEX.512 is not exercised (the native oracle traces only the low 256
// bits of each ymm slot), so all sources are xmm/ymm.

	.text
	.globl _start

	// dirty window prefill: both halves from the dirty table
	.macro prefill win
	vmovdqa64 dirty(%rip), %ymm3
	vmovdqu %ymm3, \win(%rip)
	vmovdqu %ymm3, 32+\win(%rip)
	.endm

_start:
	movq $0xa5, %rax
	kmovq %rax, %k2

	// ===== VPMOVDW memory stores: ymm source -> exactly 16 bytes =====
	prefill win1
	vmovdqa64 dpat(%rip), %ymm0
	vpmovdw %ymm0, win1(%rip)
	vmovdqu win1(%rip), %ymm8
	// masked: elements 0,2,5,7 written; the rest of the window dirty
	prefill win1
	vpmovdw %ymm0, win1(%rip){%k2}
	vmovdqu win1(%rip), %ymm9

	// ===== VPMOVDW memory stores: xmm source -> exactly 8 bytes =====
	prefill win2
	vmovdqa64 dpat(%rip), %xmm1
	vpmovdw %xmm1, win2(%rip)
	vmovdqu win2(%rip), %ymm10
	prefill win2
	vpmovdw %xmm1, win2(%rip){%k2}
	vmovdqu win2(%rip), %ymm11

	// ===== register forms: dest zeroed above the converted width =====
	vmovdqa64 dirty(%rip), %ymm4
	vpmovdw %ymm0, %xmm4
	vmovdqa64 dirty(%rip), %ymm5
	vpmovdw %xmm1, %xmm5
	vmovdqa64 dirty(%rip), %ymm6
	vpmovdw %ymm0, %xmm6{%k2}
	vmovdqa64 dirty(%rip), %ymm7
	vpmovdw %ymm0, %xmm7{%k2}{z}

	// ===== VPMOVSQD: signed saturation edges =====
	// qpos lanes: in-range, INT32_MAX, positive overflow, positive
	// overflow. qneg lanes: INT32_MIN, negative overflow, INT64_MIN,
	// INT64_MAX.
	prefill win1
	vmovdqa64 qpos(%rip), %ymm0
	vpmovsqd %ymm0, win1(%rip)
	vmovdqu win1(%rip), %ymm12
	prefill win1
	vmovdqa64 qneg(%rip), %ymm0
	vpmovsqd %ymm0, win1(%rip)
	vmovdqu win1(%rip), %ymm13
	prefill win2
	vmovdqa64 qneg(%rip), %xmm1
	vpmovsqd %xmm1, win2(%rip)
	vmovdqu win2(%rip), %ymm14
	// register form: 4 dwords, upper views zeroed
	vmovdqa64 dirty(%rip), %ymm4
	vpmovsqd %ymm0, %xmm4

	// ===== VPMOVUSWB: unsigned saturation of an unsigned source =====
	prefill win1
	vmovdqa64 wpat(%rip), %ymm0
	vpmovuswb %ymm0, win1(%rip)
	vmovdqu win1(%rip), %ymm15
	prefill win2
	vmovdqa64 wpat(%rip), %xmm1
	vpmovuswb %xmm1, win2(%rip)
	vmovdqu win2(%rip), %ymm8
	vmovdqa64 dirty(%rip), %ymm4
	vpmovuswb %ymm0, %xmm4{%k2}

	// ===== VPMOVWB truncates (it is not a saturating convert) =====
	prefill win1
	vpmovwb %ymm0, win1(%rip)
	vmovdqu win1(%rip), %ymm9

	// ===== VPMOVDB / VPMOVQD truncation extents =====
	prefill win2
	vmovdqa64 dpat(%rip), %xmm1
	vpmovdb %xmm1, win2(%rip)
	vmovdqu win2(%rip), %ymm10
	prefill win1
	vpmovqd %ymm0, win1(%rip)
	vmovdqu win1(%rip), %ymm11

	// ===== vector -> mask: MSB (sign) extraction =====
	vmovdqa64 dpat(%rip), %xmm0
	vpmovb2m %xmm0, %k1
	kmovq %k1, %rax
	vmovdqa64 dpat(%rip), %ymm1
	vpmovb2m %ymm1, %k1
	kmovq %k1, %rbx
	vpmovw2m %ymm1, %k1
	kmovq %k1, %rcx
	vpmovd2m %ymm1, %k1
	kmovq %k1, %rdx
	vmovdqa64 qneg(%rip), %ymm2
	vpmovq2m %ymm2, %k1
	kmovq %k1, %r8

	// ===== mask -> vector (kept for symmetry with the b2m direction) =====
	vpmovm2b %k2, %xmm3
	vpmovm2d %k2, %xmm4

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
	/* dword sources: in-range bytes, byte-range edges, negatives */
dpat:
	.long 0x00000012, 0x000000ff, 0x00000100, 0x00007fff
	.long 0x00008000, 0x00000080, 0x0000007f, 0xffffffff
	.long 0xffffff80, 0xffffff7f, 0xdeadbeef, 0x12345678
	.long 0x9abcdef0, 0x55aa55aa, 0x80000000, 0x7fffffff
	.p2align 6
	/* qword sources, positive side: in-range, INT32_MAX, overflows */
qpos:
	.quad 0x0000000000000123, 0x000000007fffffff
	.quad 0x0000000180000000, 0x000000027fffffff
	.p2align 6
	/* qword sources, negative side: INT32_MIN, overflows, INT64_MIN/MAX */
qneg:
	.quad 0xffffffff80000000, 0xfffffffef0000000
	.quad 0x8000000000000000, 0x7fffffffffffffff
	.p2align 6
	/* word sources: unsigned-saturation edges (0x8000 -> 0xff on hw) */
wpat:
	.word 0x00ff, 0x0100, 0x7fff, 0x8000
	.word 0xff80, 0x0001, 0xffff, 0x0000
	.word 0x0080, 0x0081, 0x1234, 0xdead
	.word 0x5555, 0xaabb, 0x7fff, 0x0002

	.section .bss
	.p2align 6
win1:	.space 64
	.p2align 6
win2:	.space 64
	.section .note.GNU-stack,"",@progbits
