/* SM3/SM4 probe instructions as HAND-ENCODED `.inst` words -- the arm64cpuid.pl
   probe shapes (sm4e/sm3partw1) and the sm3/sm4-armv8.pl round-op shapes
   (sm4ekey/sm3ss1/sm3tt1a/sm3tt2b). Compile-only: this host has no SM3/SM4
   hardware, but the sarcasm decode + verbatim passthrough must accept them all
   (the default non-SARCASM openssl build emits exactly these words). */
	.text
	.globl	sm4_ops
	.type	sm4_ops, %function
sm4_ops:                        ;! void(ptr, ptr)
	ldr	q0, [x1]
	ldr	q1, [x1, #16]
	ldr	q2, [x1, #32]
	ldr	q3, [x1, #48]
	.inst	0xcec08400	// sm4e v0.4s, v0.4s
	.inst	0xce62c820	// sm4ekey v0.4s, v1.4s, v2.4s
	.inst	0xce60c004	// sm3partw1 v4.4s, v0.4s, v3.4s
	.inst	0xce4720c5	// sm3ss1 v5.4s, v6.4s, v7.4s, v8.4s
	.inst	0xce439004	// sm3tt1a v4.4s, v0.4s, v3.s[1]
	.inst	0xce43bc04	// sm3tt2b v4.4s, v0.4s, v3.s[3]
	str	q0, [x0]
	ret
	.size	sm4_ops, .-sm4_ops
	.section	.note.GNU-stack,"",@progbits
