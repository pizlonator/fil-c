/* An EXPORTED (.globl) label in a read-only data section: the round-F arm64
   exported-data port (the collector segments the block at the exported label
   and arm64_glue emits the DO plus the GP flight-pointer cache, the GS
   slow-init and the pizlonated_<sym> getter in arm64 machine code). The C
   driver reads the table through the plain extern — filcc resolves the access
   through the getter — mirroring sarcasm-global-c-side-att. */
	.text
	.global	f
	.type	f, %function
f:                              ;! unsigned(long)
	adrp	x8, myconsts
	add	x8, x8, #:lo12:myconsts
	ldr	w0, [x8, x0, lsl #2]
	ret
	.size	f, .-f
	.section	.rodata
	.global	myconsts
myconsts:
	.word	0x11111111, 0x22222222, 0x33333333, 0x44444444
