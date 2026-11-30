# Conflicting frame-pointer establishments (arm64). The body establishes x29
# twice with different resulting depths: `mov x29, sp` right below the 16-byte
# push (x29 = entry - 16) and then `add x29, sp, #16` at the same depth
# (x29 = entry + 0 — the delta moves the anchor). A `mov sp, x29` restore lands
# at the establishment's depth minus the delta, and with two anchors the restore
# has no provable depth — the model cannot key the post-restore accesses — so
# sarcasm rejects fail-closed instead of picking one.
	.text
	.globl	fpconf
	.type	fpconf, %function
fpconf:                         ;! long(void)
	stp	x29, x30, [sp, #-16]!
	mov	x29, sp
	add	x29, sp, #16
	mov	sp, x29
	ldp	x29, x30, [sp], #16
	ret
	.size	fpconf, .-fpconf
	.section	.note.GNU-stack,"",@progbits
