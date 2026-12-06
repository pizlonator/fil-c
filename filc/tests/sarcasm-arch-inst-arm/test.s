/* The `.arch` forwarding + the data-section `.inst` behavior, pinned directly:
   1. the input's `.arch armv8.2-a+sve2` directive forwards to the output (the
      sarcasm-emitted assembly keeps it), so the spelled-SVE mnemonics assemble
      feature-gate-free in the sarcasm output;
   2. `.inst` in a DATA section is rejected (data objects take scalar
      initializers only) -- see the companion reject test. In THIS test the
      data-section word is spelled as the equivalent .long, which the
      data-object collector emits verbatim; the function body's `.inst`
      decodes through arm64_dotinst and the spelled SVE mnemonic assembles
      thanks to the forwarded .arch. */

	.arch	armv8.2-a+sve2

	.section	.rodata
	.globl	inst_data
	.type	inst_data, %object
	.align	4
inst_data:
	.long	0x04a03000	// eor z0.d, z0.d, z0.d -- data (the same bits the
				// chacha-armv8-sve.pl probes encode as .inst)
	.size	inst_data, 4

	.text
	.globl	f
	.type	f, %function
f:                              ;! void(ptr, ptr)
	ldr	q0, [x0]
	ldr	q1, [x0, #16]
	add	z0.s, z0.s, z1.s	// a SPELLED SVE mnemonic: assembles only
					// because the .arch forwarded above
	str	q0, [x1]
	.inst	0x04a10000	// add z0.s, z0.s, z1.s -- the same op via .inst
	str	q0, [x1]
	ret
	.size	f, .-f
	.section	.note.GNU-stack,"",@progbits
