/* An ANNOTATED branch to a mid-body label of another function: the annotation
   does not rescue a non-entry target (the cross-function-jump rewrite only
   resolves annotated entries, entry-adjacent aliases, and annotated externs;
   the B2 shared-tail mid-body join is x86_64-only). */
	.text
	.global	f
	.type	f, %function
f:                              ;! long(long)
	b	bar.mid            ;! long(long)
	.size	f, .-f
	.global	bar
	.type	bar, %function
bar:                            ;! long(long)
	add	x0, x0, #1
bar.mid:
	add	x0, x0, #2
	ret
	.size	bar, .-bar
