# Signature-mismatch generic (buffer-CC) path with a 14-word callsite signature:
# cread is not defined in this module, so the direct call resolves through the weak
# pizlonatedFI<sig>_cread callsite thunk. The callsite declares
# cread long(ptr,ptr,ptr,ptr,ptr,long,long,long,long) but cread is really long(ptr),
# so the thunk's signature check misses and it takes the generic buffer-CC path --
# marshalling all fourteen argument words (the register-resident ones from its hold
# pool, the stack-resident ones read back above its frame) into my_thread's CC
# buffer, then unmarshalling the one-word result into the fast-CC return register
# (x1), whose web the transform delivers as the call's x0 value.
	.text
	.globl	callcread
	.type	callcread, %function
callcread:                      ;! long(ptr)
	mov	x1, x0
	mov	x2, x0
	mov	x3, x0
	mov	x4, x0
	mov	x5, #9
	bl	cread           ;! long(ptr, ptr, ptr, ptr, ptr, long, long, long, long)
	ret
	.size	callcread, .-callcread
	.section	.note.GNU-stack,"",@progbits
