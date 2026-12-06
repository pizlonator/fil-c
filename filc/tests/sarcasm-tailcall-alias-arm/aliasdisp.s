	.text
	.globl	alias_disp
	.type	alias_disp, %function
alias_disp:                     ;! long(long,long)
	cmp	x0, #1
	b.eq	post_alias              // the .Lv8_entry shape: a POST-alias label
	cmp	x0, #2
	b.eq	pre_alias               // a PRE-alias label (before the entry)
	cmp	x0, #3
	b.eq	post_alias_2            // the second variant's POST-alias
	// the scalar fall-through: v (x1 rides through untouched)
	mov	x0, x1
	ret
	.size	alias_disp, .-alias_disp
	.type	variant_one, %function
pre_alias:
variant_one:                    ;! long(long,long)
	add	x0, x1, #53             // v + 53 = 63
	ret
	.size	variant_one, .-variant_one
	.type	variant_two, %function
variant_two:                    ;! long(long,long)
post_alias:
	add	x0, x1, #41             // v + 41 = 51
	ret
	.size	variant_two, .-variant_two
	.type	variant_three, %function
variant_three:                  ;! long(long,long)
post_alias_2:
	add	x0, x1, #74             // v + 74 = 84
	ret
	.size	variant_three, .-variant_three
	.section	.note.GNU-stack,"",@progbits
