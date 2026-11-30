# The `ldp w…, w…` hazard on incoming AAPCS stack arguments (arm64). A 32-bit
# element pair whose first element lands on a declared incoming stack-argument
# word reads that word's HIGH half as its second element — and the high half is
# a distinct yolo slot web the transform never seeds (only the whole-word web
# yoloSlotNum(ys) is fed from the incoming fast-CC stack words), so redirecting
# the pair would leave the second destination register uninitialized at runtime.
# sarcasm must reject the instruction fail-closed at compile time. This mirrors
# the sarcasm-sig-stackargs-arm shape: a 10-argument signature whose arguments 9
# and 10 are AAPCS stack arguments sitting ABOVE the author's own 96-byte frame
# (read there at entry, [sp, #96] = argument 9's word base), with the pair load
# replacing the whole-word reads the passing test uses.
	.text
	.globl	sum8w
	.type	sum8w, %function
sum8w:                          ;! long(ptr, ptr, long, ptr, long, ptr, ptr, ptr, ptr, ptr)
	stp	x29, x30, [sp, #-96]!
	mov	x29, sp
	ldp	w10, w11, [sp, #96]
	ldp	x29, x30, [sp], #96
	ret
	.size	sum8w, .-sum8w
	.section	.note.GNU-stack,"",@progbits
