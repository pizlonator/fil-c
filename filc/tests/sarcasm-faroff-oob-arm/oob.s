/* The far-offset bounds check must cover the FULL offset: a 16-byte vector
   load starting at base+4112 against an object that ends at base+4112 traps
   (the check address is base+4096+16, so the upper-bound compare sees the
   true access range; a check that dropped either split half would pass this
   as in-bounds). */
	.text
	.globl	load_far_oob
	.type	load_far_oob, %function
load_far_oob:                   ;! void(ptr, ptr)
	ldr	q0, [x1, #4112]
	str	q0, [x0]
	ret
	.size	load_far_oob, .-load_far_oob
	.section	.note.GNU-stack,"",@progbits
