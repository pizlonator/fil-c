# arm64 mirror of sarcasm-sig-manyw-att: long(ptr,ptr,long,ptr,ptr,int) is TEN
# fast-CC argument words (2+2+1+2+2+1) — words 0..5 pack into x2..x7 and words
# 6..9 arrive on the stack at [entry_sp + 0..31]. Arg 4's intval rides x7 (dense
# word 5) while its capability lower is the FIRST stack word — a pointer
# straddling the register/stack boundary, unpacked in both halves by the entry
# unpack (register move + loadInArg) and rooted like any pointer argument. Every
# argument is consumed so the test proves each one landed in its yolo AAPCS
# register (x0..x5 respectively): the pointers get ordinary (bounds-checked)
# loads, the ints are summed in.
	.text
	.globl	sum6w
	.type	sum6w, %function
sum6w:                          ;! long(ptr, ptr, long, ptr, ptr, int)
	ldr	x9, [x0]
	ldr	x10, [x1]
	add	x9, x9, x10
	add	x9, x9, x2
	ldr	x10, [x3]
	add	x9, x9, x10
	ldr	x10, [x4]
	add	x9, x9, x10
	add	x9, x9, x5
	mov	x0, x9
	ret
	.size	sum6w, .-sum6w
	.section	.note.GNU-stack,"",@progbits
