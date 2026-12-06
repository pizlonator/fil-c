/* A mid-body shared-tail join (B2 cross-function jump): the arm64
   cross-function-jump port supports the B1 shapes (branches to signatured
   entries, entry-adjacent aliases, and annotated externs) but the B2 region
   cloning stays x86_64-only, so a jump into another function's mid-body keeps
   the clean cross-function-branch rejection. */
	.text
	.global	foo
	.type	foo, %function
foo:                            ;! long(long)
	mov	x9, x0
	b	bar.mid
	.size	foo, .-foo
	.global	bar
	.type	bar, %function
bar:                            ;! long(long)
	add	x0, x0, #1
bar.mid:
	add	x0, x0, #2
	ret
	.size	bar, .-bar
