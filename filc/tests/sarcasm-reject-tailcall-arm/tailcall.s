/* A branch to a symbol that is not a signature-annotated function entry, an
   entry-adjacent alias, or an annotated extern is a cross-function branch with
   no resolvable target: it keeps the plain rejection. (An ANNOTATED branch to
   an extern is supported since the arm64 cross-function-jump port — it compiles
   into a full-CC call; see sarcasm-tailcall-extern-arm. Branches to local
   labels are fine.) */
	.text
	.global	f
	.type	f, %function
f:                              ;! void(ptr)
	stp	x29, x30, [sp, -16]!
	mov	x29, sp
	b	somefunc
	ldp	x29, x30, [sp], 16
	ret
	.size	f, .-f

