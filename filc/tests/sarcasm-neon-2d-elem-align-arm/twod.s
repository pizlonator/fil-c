/* The element-size rule's strictness side (issue #390): an 8-byte-element
   arrangement (.2d, and .1d likewise) demands 8-byte alignment, exactly
   like pizlonated clang for vld1q_u64/vld1_s64 (verified: filcc's
   vld1q_u64 at offset 4 traps "alignment requirement of 8 bytes not met").
   This dir exercises the two-register .2d form only: ld2d runs and traps
   first, so this dir cannot also exercise .1d — that form's 8-byte demand
   (the change's only intentional tightening: the old rule checked the
   8-byte ld1 {v0.1d} access at align 1) is pinned at runtime by
   sarcasm-ld1d-elem-align-arm. An assembly author who wants byte-granular
   access on this buffer writes .16b instead (see
   sarcasm-neon-elem-align-arm). These traps are fail-closed, never looser
   than the architecture (which would tolerate them at align 1). */
	.text
	.globl	ld2d
	.type	ld2d, %function
ld2d:                           ;! void(ptr)
	ld1	{v0.2d}, [x0]
	ret
	.size	ld2d, .-ld2d
	.section	.note.GNU-stack,"",@progbits
