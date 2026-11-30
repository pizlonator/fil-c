# The GCM/aesni_ocb_encrypt shape on arm64: long(ptr,ptr,long,ptr,long,ptr,ptr,ptr,ptr,ptr)
# is EIGHTEEN fast-CC argument words, and arguments 9 and 10 (the two trailing
# pointers) are AAPCS STACK arguments the body reads AT ENTRY via ldr [sp, #96] /
# [sp, #104] (above the author's own 96-byte frame). sarcasm redirects those reads to
# virtual argument-slot webs fed from the incoming fast-CC words 8..11 (intval +
# capability lower each), so the loads through them are bounds-checked exactly like
# register arguments.
	.text
	.globl	sum8w
	.type	sum8w, %function
sum8w:                          ;! long(ptr, ptr, long, ptr, long, ptr, ptr, ptr, ptr, ptr)
	stp	x29, x30, [sp, #-96]!
	mov	x29, sp
	ldr	x10, [sp, #96]
	ldr	x11, [sp, #104]
	ldr	x9, [x0]
	ldr	x12, [x1]
	add	x9, x9, x12
	add	x9, x9, x2
	ldr	x12, [x3]
	add	x9, x9, x12
	add	x9, x9, x4
	ldr	x12, [x5]
	add	x9, x9, x12
	ldr	x12, [x6]
	add	x9, x9, x12
	ldr	x12, [x7]
	add	x9, x9, x12
	ldr	x12, [x10]
	add	x9, x9, x12
	ldr	x12, [x11]
	add	x9, x9, x12
	mov	x0, x9
	ldp	x29, x30, [sp], #96
	ret
	.size	sum8w, .-sum8w
	.section	.note.GNU-stack,"",@progbits
