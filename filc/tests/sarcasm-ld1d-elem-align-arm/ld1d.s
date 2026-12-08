/* Issue #390 tightening pin: ld1 {v0.1d} moves one 8-byte element, and the
   element-size rule demands 8-byte alignment for it. Under the old rule
   ("8 if the access is 16+ bytes, else 1") this 8-byte access was checked
   at align 1, so base+4 (in bounds, 4 mod 8) passed before the fix and
   traps with "alignment requirement of 8 bytes not met." now. This test
   pins that tightening at runtime; the .2d form, whose demand was already
   8 before and after, is exercised by sarcasm-neon-2d-elem-align-arm. */
	.text
	.globl	ld1d
	.type	ld1d, %function
ld1d:                           ;! void(ptr)
	ld1	{v0.1d}, [x0]
	ret
	.size	ld1d, .-ld1d
	.section	.note.GNU-stack,"",@progbits
