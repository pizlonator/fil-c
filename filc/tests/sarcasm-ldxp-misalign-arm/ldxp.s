/* The exclusive PAIR load demands NATURAL 16-byte alignment: ldxp/ldaxp
   (and stxp/stlxp) fault on unaligned addresses on LSE2-less hardware, so
   sarcasm checks size==alignment==16 itself — an 8-aligned-but-not-16
   address must give the deterministic filc alignment trap (with the TRUE
   16-byte alignment, via the dedicated aligned-access fail stub), never a
   raw hardware Alignment fault. Pin for the issue-#390 change: the vector
   relaxation must not touch the exclusive/atomic family. */
	.text
	.globl	ldxppair
	.type	ldxppair, %function
ldxppair:                       ;! void(ptr)
	ldxp	x2, x3, [x0]
	ret
	.size	ldxppair, .-ldxppair
	.section	.note.GNU-stack,"",@progbits
