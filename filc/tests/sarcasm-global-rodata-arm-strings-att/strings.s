/* An .asciz string table read byte-by-byte through an adrp+add :lo12: pair
   (the string is collected into the data object, decoded, and re-emitted as
   .byte lists, so the payload size is exact by construction). */
	.section	.rodata
msg:
	.asciz	"filc"
	.type	msg, %object
	.size	msg, 5

	.text
	.globl	strsum
	.type	strsum, %function
strsum:                         ;! long()
	adrp	x1, msg
	add	x1, x1, :lo12:msg
	ldrb	w2, [x1, #0]
	ldrb	w3, [x1, #1]
	ldrb	w4, [x1, #2]
	ldrb	w5, [x1, #3]
	ldrb	w6, [x1, #4]
	add	w0, w2, w3
	add	w0, w0, w4
	add	w0, w0, w5
	add	w0, w0, w6
	ret
	.size	strsum, .-strsum
	.section	.note.GNU-stack,"",@progbits
