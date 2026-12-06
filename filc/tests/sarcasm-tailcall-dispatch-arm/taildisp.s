/* The vpaes_cbc_encrypt shape: the dispatcher's conditional dispatch branch to
   a same-file signatured function, both paths live, x30 untouched by the
   branch (the tail branch is the last thing the dispatch path does). */
	.text
	.globl	disp_sel
	.type	disp_sel, %function
disp_sel:                       ;! long(long,ptr)
	cbnz	x0, .Lsel_variant
	// fall-through path: 5 + (the load the body does itself)
	mov	x0, #5
	ret
.Lsel_variant:
	// conditional dispatch to the variant body (the vpaes b.eq shape)
	b	variant_body
	.size	disp_sel, .-disp_sel
	.type	variant_body, %function
variant_body:                   ;! long(long,ptr)
	// reads the dispatcher's untouched argument webs: x0 = mode, x1 = buf
	ldr	x9, [x1]
	add	x0, x0, x9
	add	x0, x0, x0          // mode*2 + 2*(*buf); mode=1, *buf=7 -> 15
	add	x0, x0, #91         // -> 107
	ret
	.size	variant_body, .-variant_body
	.globl	disp_sink
	.type	disp_sink, %function
disp_sink:                      ;! void(ptr,long)
	// the void-returning dispatch: mode != 3 falls through to a local ret,
	// mode == 3 tail-branches into sink_body
	mov	x10, #3
	cmp	x1, x10
	b.ne	1f
	b	sink_body
1:
	ret
	.size	disp_sink, .-disp_sink
	.type	sink_body, %function
sink_body:                      ;! void(ptr,long)
	// records through the pointer argument (a checked store: buf[0] = mode)
	// and hands the buffer pointer back through the second argument's low
	// bits observed by the driver; the dispatcher's x1 (mode) rides through
	// untouched
	str	x1, [x0]
	ret
	.size	sink_body, .-sink_body
	.section	.note.GNU-stack,"",@progbits
