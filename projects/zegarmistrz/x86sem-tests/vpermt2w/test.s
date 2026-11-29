 .text
.globl _start

// VPERMT2W (AVX512_VBMI, EVEX-only): "full permute from two tables
// overwriting a table".  The DEST register's OLD value is table 1 (indices
// 0..KL-1) and SRC2 is table 2 (indices KL..2*KL-1); the index elements are
// SRC1's words, whose low log2(KL) bits pick the offset inside ONE table and
// bit log2(KL) picks the table (0 = old DEST, 1 = SRC2), with the remaining
// high bits ignored.  Index words 0x1042/0x0041-style probes pin the
// high-bit-ignoring rule.
//
// Only the EVEX.128 and EVEX.256 forms are exercised here: the native
// oracle traces ymm0..15 as 512-bit slots whose upper 256 bits are always
// zero, so data is confined to the traced low lanes (EVEX.512 results would
// live above that window).

_start:
	movq $-1, %rax
	kmovq %rax, %k1
	movq $0x00a5a5a5a5a5a5a5, %rax
	kmovq %rax, %k2

	/* ===== 128-bit: KL=8 words, select bit 3 ===== */
	leaq t1_128(%rip), %rax
	vmovdqa64 (%rax), %xmm0            /* old dest = table 1 */
	leaq t2_128(%rip), %rax
	vmovdqa64 (%rax), %xmm1            /* src2 = table 2 */
	leaq idx_128_a(%rip), %rax
	vmovdqa64 (%rax), %xmm2            /* index words 0..7: table 1 */
	vpermt2w %xmm1, %xmm2, %xmm0
	vmovdqa64 %xmm0, %xmm4
	leaq t1_128(%rip), %rax
	vmovdqa64 (%rax), %xmm0
	leaq idx_128_b(%rip), %rax
	vmovdqa64 (%rax), %xmm2            /* index words 8..15: table 2 */
	vpermt2w %xmm1, %xmm2, %xmm0
	vmovdqa64 %xmm0, %xmm5
	leaq t1_128(%rip), %rax
	vmovdqa64 (%rax), %xmm0
	leaq idx_128_c(%rip), %rax
	vmovdqa64 (%rax), %xmm2            /* high garbage bits ignored */
	vpermt2w %xmm1, %xmm2, %xmm0
	vmovdqa64 %xmm0, %xmm6

	/* ===== 256-bit: KL=16 words, select bit 4 ===== */
	leaq t1_256(%rip), %rax
	vmovdqa64 (%rax), %ymm0
	leaq t2_256(%rip), %rax
	vmovdqa64 (%rax), %ymm1
	leaq idx_256_a(%rip), %rax
	vmovdqa64 (%rax), %ymm2            /* index words 0..15: table 1 */
	vpermt2w %ymm1, %ymm2, %ymm0
	vmovdqa64 %ymm0, %ymm7
	leaq t1_256(%rip), %rax
	vmovdqa64 (%rax), %ymm0
	leaq idx_256_b(%rip), %rax
	vmovdqa64 (%rax), %ymm2            /* index words 16..31: table 2 */
	vpermt2w %ymm1, %ymm2, %ymm0
	vmovdqa64 %ymm0, %ymm8

	/* masked merge: enabled lanes from the tables, disabled keep old dest */
	leaq t1_256(%rip), %rax
	vmovdqa64 (%rax), %ymm11
	leaq idx_256_a(%rip), %rax
	vmovdqa64 (%rax), %ymm2
	vpermt2w %ymm1, %ymm2, %ymm11{%k2}
	vmovdqa64 %ymm11, %ymm9
	/* masked zeroing */
	vpermt2w %ymm1, %ymm2, %ymm11{%k2}{z}
	vmovdqa64 %ymm11, %ymm10

	/* memory-source form (m256) */
	leaq t1_256(%rip), %rax
	vmovdqa64 (%rax), %ymm0
	leaq t2_256(%rip), %rax
	vpermt2w (%rax), %ymm2, %ymm0
	vmovdqa64 %ymm0, %ymm12

	nop

/* --- zegarmistrz harness epilogue (not part of the original test) --- */
movq $60, %rax
xorq %rdi, %rdi
syscall

	.section .rodata
	.p2align 4
t1_128:	.rept 8
	.word 0x4000 + (. - t1_128)/2
	.endr
t2_128:	.rept 8
	.word 0x8000 + (. - t2_128)/2
	.endr
idx_128_a:
	.rept 8
	.word . - idx_128_a
	.endr
idx_128_b:
	.rept 8
	.word . - idx_128_b
	.endr
idx_128_c:
	.word 0x1042, 0x1043, 0x1fc0, 0x0021
	.word 0x0ff0, 0x7fff, 0x8000, 0xffff
	.p2align 5
t1_256:	.rept 16
	.word 0x4000 + (. - t1_256)/2
	.endr
t2_256:	.rept 16
	.word 0x8000 + (. - t2_256)/2
	.endr
idx_256_a:
	.rept 16
	.word . - idx_256_a
	.endr
idx_256_b:
	.rept 16
	.word . - idx_256_b
	.endr
	.section .note.GNU-stack,"",@progbits
