/* Issue #390 follow-up: relaxing the VECTOR alignment requirement to the
   element size must not loosen the BOUNDS check. A 16-byte ld1 {v0.16b} at
   base+12 of a 16-byte object is element-aligned (align 1) and must fail
   on BOUNDS ("cannot read 16 bytes"), not on alignment. This pins the
   bounds check only: the runtime reports bounds failures before alignment
   failures, so the observable message is identical with or without the
   alignment relaxation — this test is NOT evidence of the relaxation
   itself (that difference is only observable via the golden-sweep
   metadata diff). */
	.text
	.globl	oob16
	.type	oob16, %function
oob16:                          ;! void(ptr)
	ld1	{v0.16b}, [x0]
	ret
	.size	oob16, .-oob16
	.section	.note.GNU-stack,"",@progbits
