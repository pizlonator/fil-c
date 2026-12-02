/* The join at .L2 merges x3's two defs into one register web whose defs copy
   from two different pointer origins (x0 vs x1). The round-F arm64 dynamic-
   lower widening (previously x86_64-only) handles this: the web widens to a
   lockstep lower, so the store's capability tracks whichever origin the join
   selected at runtime. Both origins are writable C buffers handed in as
   arguments; the C driver checks the store landed in the selected one. */
	.text
	.global	f
	.type	f, %function
f:                              ;! void(ptr, ptr, long)
	ldr	x2, [x0]        // scalar condition (plain load, not a pointer source)
	cbz	x2, .L1
	mov	x3, x0
	b	.L2
.L1:
	mov	x3, x1
.L2:
	str	x2, [x3, #8]    ;! store ptr
	ret
	.size	f, .-f
