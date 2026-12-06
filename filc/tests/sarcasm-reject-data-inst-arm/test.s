/* `.inst` in a DATA section is rejected: data objects take scalar initializers
   only (the .inst words in the chacha-armv8-sve.pl probes are FUNCTION-BODY
   statements; a data-section .inst would be data the model cannot attribute --
   spell it as .long, which the data-object collector emits verbatim). */
	.section	.rodata
	.globl	d
	.type	d, %object
	.align	4
d:
	.inst	0x04a03000
	.size	d, 4
	.text
	.globl	f
	.type	f, %function
f:                              ;! void()
	ret
	.size	f, .-f
	.section	.note.GNU-stack,"",@progbits
