/* The SVE first-fault register read (rdffr) is unmodeled SVE state: sarcasm
   models the SVE predicate/vector families listed in arm64_dotinst's SVE
   groups, but the first-fault register is a piece of SVE architectural state
   the model cannot represent. */
	.arch armv8-a+sve2
	.text
	.globl	f
	.type	f, %function
f:                              ;! void()
	rdffr	p0.b
	ret
	.size	f, .-f
	.section	.note.GNU-stack,"",@progbits
