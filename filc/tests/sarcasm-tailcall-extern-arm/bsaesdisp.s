	.text
	.globl	bsaes_disp
	.type	bsaes_disp, %function
bsaes_disp:                     ;! long(long)
	cmp	x0, #10
	bhs	1f
	// the small path tail-branches the extern worker (the bsaes
	// `b AES_cbc_encrypt` shape; the inline signature is what marshals)
	b	ext_worker              ;! long(long)
1:
	add	x0, x0, #4096
	ret
	.size	bsaes_disp, .-bsaes_disp
	.section	.note.GNU-stack,"",@progbits
