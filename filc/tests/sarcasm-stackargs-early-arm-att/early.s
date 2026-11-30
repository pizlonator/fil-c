# Depth-aware incoming-argument keying: the read BEFORE the prologue (review
# round 3, repro C — the most natural spelling in real wolfSSL/OpenSSL-style
# arm64 asm). h9 takes nine arguments: eight pointers (x0..x7) and one long —
# argument 9 is an AAPCS stack argument at [entry_sp + 0]. The body reads it
# FIRST THING (sp = entry_sp, before any frame setup), then runs the prologue.
# At entry the net sp adjustment is 0, so the read's frame coordinate is
# 0 - 0 + 16 = 16 = band word (16 - 16) / 8 = 0 = argument 9, and the read
# redirects to its yolo slot web. The pre-depth-aware pass probed at the plain
# displacement (0 - 16 < 0: probe miss), the read fell through to the ordinary
# bounds check, keyed the UNSEEDED frame-slot web 0 and printed garbage.
	.text
	.globl	h9
	.type	h9, %function
h9:                             ;! long(ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, long)
	ldr	x10, [sp]
	stp	x29, x30, [sp, #-16]!
	mov	x0, x10
	ldp	x29, x30, [sp], #16
	ret
	.size	h9, .-h9
	.section	.note.GNU-stack,"",@progbits
