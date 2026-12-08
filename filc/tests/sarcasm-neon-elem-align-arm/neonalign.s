/* Issue #390: on arm64 sarcasm used to demand 8-byte alignment of every
   16+-byte vector access (and nothing of smaller accesses), so assembly
   reading an ordinary 4-byte-aligned buffer through a whole-q-register
   access trapped. The alignment requirement for VECTOR accesses is now the
   arrangement's ELEMENT size for the contiguous whole-vector/multi-structure
   forms (what pizlonated clang itself demands:
   vld1q_* compiles to `load <N x iM>, align M` and the aarch64_neon_ldN
   intrinsics get the element size), and 1 for the whole-register forms and
   the single-structure replicate/lane forms (clang IRgen lowers those to
   plain integer accesses, which filcc never alignment-checks). The plain
   data-transfer family is unaligned-tolerant in the architecture
   (AArch64_UnalignedAccessFaults: only exclusive/atomic and acquire/release
   forms fault, when SCTLR_EL1.A=0), so none of these under-check.
   Every shape here touches memory through a not-8-aligned address. The old
   rule was "8 if the access is 16+ bytes (total, across registers), else
   1", so before the fix the 16+-byte shapes (copy16b, copyq, copy2x16b,
   copypairq, copy4s, copy8h, ld2_8b — two 8-byte registers = 16,
   stq_misdst, ldq_writeback) each trapped "alignment requirement of 8
   bytes not met", while the <=8-byte shapes (copy8b, copy2s — 8-byte
   arrangements; ld1r4s, lane2s — single 4-byte elements) were already
   checked at align 1 and passed. */
	.text
	.globl	copy16b
	.type	copy16b, %function
copy16b:                        ;! void(ptr, ptr)
	ld1	{v0.16b}, [x1]
	st1	{v0.16b}, [x0]
	ret
	.size	copy16b, .-copy16b
	.globl	copyq
	.type	copyq, %function
copyq:                          ;! void(ptr, ptr)
	ldr	q0, [x1]
	str	q0, [x0]
	ret
	.size	copyq, .-copyq
	.globl	copy2x16b
	.type	copy2x16b, %function
copy2x16b:                      ;! void(ptr, ptr)
	ld1	{v0.16b, v1.16b}, [x1]
	st1	{v0.16b, v1.16b}, [x0]
	ret
	.size	copy2x16b, .-copy2x16b
	.globl	copypairq
	.type	copypairq, %function
copypairq:                      ;! void(ptr, ptr)
	ldp	q0, q1, [x1]
	stp	q0, q1, [x0]
	ret
	.size	copypairq, .-copypairq
	.globl	copy4s
	.type	copy4s, %function
copy4s:                         ;! void(ptr, ptr)
	ld1	{v0.4s}, [x1]
	st1	{v0.4s}, [x0]
	ret
	.size	copy4s, .-copy4s
	.globl	copy8h
	.type	copy8h, %function
copy8h:                         ;! void(ptr, ptr)
	ld1	{v0.8h}, [x1]
	st1	{v0.8h}, [x0]
	ret
	.size	copy8h, .-copy8h
	.globl	copy8b
	.type	copy8b, %function
copy8b:                         ;! void(ptr, ptr)
	ld1	{v0.8b}, [x1]
	st1	{v0.8b}, [x0]
	ret
	.size	copy8b, .-copy8b
	.globl	copy2s
	.type	copy2s, %function
copy2s:                         ;! void(ptr, ptr)
	ld1	{v0.2s}, [x1]
	st1	{v0.2s}, [x0]
	ret
	.size	copy2s, .-copy2s
	.globl	ld1r4s
	.type	ld1r4s, %function
ld1r4s:                         ;! void(ptr, ptr)
	ld1r	{v0.4s}, [x1]
	st1	{v0.4s}, [x0]
	ret
	.size	ld1r4s, .-ld1r4s
	.globl	lane2s
	.type	lane2s, %function
lane2s:                         ;! void(ptr, ptr)
	movi	v0.2s, #0
	ld1	{v0.s}[1], [x1]
	st1	{v0.2s}, [x0]
	ret
	.size	lane2s, .-lane2s
	.globl	ld2_8b
	.type	ld2_8b, %function
ld2_8b:                         ;! void(ptr, ptr)
	ld2	{v0.8b, v1.8b}, [x1]
	st2	{v0.8b, v1.8b}, [x0]
	ret
	.size	ld2_8b, .-ld2_8b
	.globl	stq_misdst
	.type	stq_misdst, %function
stq_misdst:                     ;! void(ptr, ptr)
	ld1	{v0.16b}, [x1]
	st1	{v0.16b}, [x0]
	ret
	.size	stq_misdst, .-stq_misdst
	.globl	ldq_writeback
	.type	ldq_writeback, %function
ldq_writeback:                  ;! void(ptr, ptr)
	ldr	q0, [x1], #16
	str	q0, [x0]
	ret
	.size	ldq_writeback, .-ldq_writeback
	.section	.note.GNU-stack,"",@progbits
