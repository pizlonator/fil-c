/* A pointer-returning function may not tail-call a non-pointer-returning one:
   (the brancher's annotation is ptr(ptr); the callee is void(ptr)):
   the callee's return value would become the brancher's return value with a
   silently-null capability lower (the shared tailcall retIsPtr check). */
	.text
	.global	f
	.type	f, %function
f:                              ;! ptr(ptr)
	b	g                ;! void(ptr)
	.size	f, .-f
	.global	g
	.type	g, %function
g:                              ;! void(ptr)
	str	xzr, [x0]
	ret
	.size	g, .-g
