# arm64 mirror of sarcasm-sig5w-att: the md5_block_data_order shape. void(ptr,ptr,long)
# is FIVE fast-CC argument words (two pointers = 2 words each, the long is word 4) —
# beyond the six dense argument registers only in the sense that word 4 lands on the
# stack at [entry_sp + 0] (words 0..3 still pack into x2..x5), which the entry unpack
# loads into the yolo slot the SysV/AAPCS placement wants in x2. Previously rejected
# outright (">3 register args / >6 register argument words").
	.text
	.globl	copy5w
	.type	copy5w, %function
copy5w:                         ;! void(ptr, ptr, long)
	cbz	x2, .Ldone
.Lloop:
	ldrb	w9, [x1]
	strb	w9, [x0]
	add	x1, x1, #1
	add	x0, x0, #1
	subs	x2, x2, #1
	b.ne	.Lloop
.Ldone:
	ret
	.size	copy5w, .-copy5w
	.section	.note.GNU-stack,"",@progbits
