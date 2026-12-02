// Two saves capture capabilities from two different pointer origins (the two
// pointer args, each seeded with its own lower). Two restores re-attach them
// onto the SAME register web: the two defs of x10 join at .Lend (the return
// keeps the join live) and both copy from x8, so the web's natural inflow
// agrees and phase 1 converges without widening. Phase 2 then pins that joined
// web to BOTH frozen snapshots: restore-a's assignment (arg 0's lower) and
// restore-b's (arg 1's lower) fight forever -- one web cannot carry two
// capabilities, and the widening cannot unify it (restore assignments write
// the pinned web's lower directly, so the web never widens): pointer-flow
// analysis does not converge.
	.text
	.global	f
	.type	f, %function
f:                              ;! long(ptr, ptr, long)
	mov	x8, x0  //! save capability (a)
	mov	x9, x1  //! save capability (b)
	cbz	x2, .Lelse
	mov	x10, x8 //! restore capability (a)
	b	.Lend
.Lelse:
	mov	x10, x8 //! restore capability (b)
.Lend:
	mov	x0, x10
	ret
	.size	f, .-f
	.section	.note.GNU-stack,"",@progbits
