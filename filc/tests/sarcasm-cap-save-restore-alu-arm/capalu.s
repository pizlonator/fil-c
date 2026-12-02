/* arm64 mirror of sarcasm-cap-save-restore-att with the save riding an ALU op:
   `adds x9, x8, #0 //! save capability (buf)` — the armv8-mont
   `adds $np,$np,#8*4` shape (a flag-setting ALU op advancing a pointer AND
   seeding the carry a later adc consumes). The save's source selection runs
   through ptrflow's PTR_ALU classification (capSaveSource), which crashed
   ("attempt to index nil with 'adds'") on any ALU-op save before PTR_ALU was
   hoisted above its first use.
   The restore re-attaches the frozen save-point capability to a fresh web:
   the plain load in between genuinely loses the capability (a load draws its
   value from memory, never from the address register), the scalar math on the
   capability-less web cannot resurrect it, and the final dereference is
   checked against the SAVED capability — not the web's live value. */
	.text
	.global	cap_save_alu
	.type	cap_save_alu, %function
cap_save_alu:                   ;! long(ptr, long)
	mov	x8, x0
	adds	x9, x8, #0  //! save capability (buf)
	ldr	x9, [x9]            // plain load through the saved-capability web
	sub	x9, x9, x1          // clobbering scalar math on the fresh web
	add	x9, x9, x1          // ... undone (x9's value is the slot again)
	add	x10, x9, #0  //! restore capability (buf)
	ldr	x10, [x10]          // load through the RESTORED capability: the check
	mov	x0, x10
	ret
	.size	cap_save_alu, .-cap_save_alu
	.section	.note.GNU-stack,"",@progbits
