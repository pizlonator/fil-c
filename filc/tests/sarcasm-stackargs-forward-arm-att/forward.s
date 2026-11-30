# Depth-aware OUTGOING-argument keying plus the band-store redefinition (review
# round 3, repro B). p2 takes nine arguments: eight pointers (x0..x7) and one
# long — argument 9 is an AAPCS stack argument at [entry_sp + 0]. The body
# stores 42 into [sp] BEFORE allocating (sp = entry_sp: the store writes the
# caller's outgoing-window word argument 9 rode in on — a DECLARED SCALAR
# incoming slot, so the frame pass models it as a redefinition of that
# argument's yolo slot web; the web was seeded by the entry unpack and the store
# redefines it), then allocates 16 bytes and stores 99 into [sp] at the deepest
# sp (the outgoing area of the first call), calls cfn9 (which returns its 9th /
# stack argument), releases the allocation, and calls cfn9 AGAIN at sp =
# entry_sp. The second call's outgoing stack word resolves at frame coordinate
# 0 + (16 - 0) = 16 = the incoming band word 0 = argument 9's web (now 42), so
# the callee sees 99 then 42 — sum 141. The pre-depth-aware pass keyed BOTH
# callsites at the plain SLOT_BASE + 0 (and the entry-depth store onto the same
# web), so both calls forwarded 99 (printed 198).
	.text
	.globl	p2
	.type	p2, %function
p2:                             ;! long(ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, long)
	mov	x9, #42
	str	x9, [sp]
	sub	sp, sp, #16
	mov	x10, #99
	str	x10, [sp]
	bl	cfn9            ;! long(ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, long)
	add	sp, sp, #16
	mov	x11, x0
	bl	cfn9            ;! long(ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, long)
	add	x0, x0, x11
	ret
	.size	p2, .-p2
	.section	.note.GNU-stack,"",@progbits
