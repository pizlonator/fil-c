/* ARMv8 crypto + vector known-answer tests, all with the Armv8 crypto and
   vector instructions spelled as HAND-ENCODED `.inst` words -- the exact
   emission shape of OpenSSL's arm64 perlasm (aesv8-armx.pl,
   aes-sha512-armv8.pl, sha512-armv8.pl, arm64cpuid.pl). The sarcasm
   assembler decodes these words (arm64_dotinst) and passes them through
   verbatim; the runtime results below prove the decoded words both compile
   and execute exactly as the spelled instructions would:
   - aes128_roundtrip: FIPS-197 AES-128 KAT via `.inst` aese/aesmc/aesd/aesimc.
   - sha256_abc: single-block SHA256 via `.inst` sha256su0/su1/sha256h/h2.
   - clmul2: pmull/pmull2 via `.inst`, checked against a C carryless multiply.
   - xor16: eor/add (generic three-same) via `.inst`, checked in C. */

	.text
	.globl	aes128_roundtrip
	.type	aes128_roundtrip, %function
aes128_roundtrip:               ;! void(ptr, ptr)
	ldr	q0, [x0, #176]
	ldp	q1, q2, [x0]
	ldp	q3, q4, [x0, #32]
	ldp	q5, q6, [x0, #64]
	ldp	q7, q8, [x0, #96]
	ldp	q9, q10, [x0, #128]
	ldr	q11, [x0, #160]
	.inst	0x4e284820	// aese v0.16b, v1.16b
	.inst	0x4e286800	// aesmc v0.16b, v0.16b
	.inst	0x4e284840	// aese v0.16b, v2.16b
	.inst	0x4e286800	// aesmc v0.16b, v0.16b
	.inst	0x4e284860	// aese v0.16b, v3.16b
	.inst	0x4e286800	// aesmc v0.16b, v0.16b
	.inst	0x4e284880	// aese v0.16b, v4.16b
	.inst	0x4e286800	// aesmc v0.16b, v0.16b
	.inst	0x4e2848a0	// aese v0.16b, v5.16b
	.inst	0x4e286800	// aesmc v0.16b, v0.16b
	.inst	0x4e2848c0	// aese v0.16b, v6.16b
	.inst	0x4e286800	// aesmc v0.16b, v0.16b
	.inst	0x4e2848e0	// aese v0.16b, v7.16b
	.inst	0x4e286800	// aesmc v0.16b, v0.16b
	.inst	0x4e284900	// aese v0.16b, v8.16b
	.inst	0x4e286800	// aesmc v0.16b, v0.16b
	.inst	0x4e284920	// aese v0.16b, v9.16b
	.inst	0x4e286800	// aesmc v0.16b, v0.16b
	.inst	0x4e284940	// aese v0.16b, v10.16b
	eor	v0.16b, v0.16b, v11.16b
	str	q0, [x1]
	.inst	0x4e285960	// aesd v0.16b, v11.16b
	.inst	0x4e28794c	// aesimc v12.16b, v10.16b
	.inst	0x4e28792d	// aesimc v13.16b, v9.16b
	.inst	0x4e28790e	// aesimc v14.16b, v8.16b
	.inst	0x4e2878ef	// aesimc v15.16b, v7.16b
	.inst	0x4e2878d0	// aesimc v16.16b, v6.16b
	.inst	0x4e2878b1	// aesimc v17.16b, v5.16b
	.inst	0x4e287892	// aesimc v18.16b, v4.16b
	.inst	0x4e287873	// aesimc v19.16b, v3.16b
	.inst	0x4e287854	// aesimc v20.16b, v2.16b
	.inst	0x4e287800	// aesimc v0.16b, v0.16b
	.inst	0x4e285980	// aesd v0.16b, v12.16b
	.inst	0x4e287800	// aesimc v0.16b, v0.16b
	.inst	0x4e2859a0	// aesd v0.16b, v13.16b
	.inst	0x4e287800	// aesimc v0.16b, v0.16b
	.inst	0x4e2859c0	// aesd v0.16b, v14.16b
	.inst	0x4e287800	// aesimc v0.16b, v0.16b
	.inst	0x4e2859e0	// aesd v0.16b, v15.16b
	.inst	0x4e287800	// aesimc v0.16b, v0.16b
	.inst	0x4e285a00	// aesd v0.16b, v16.16b
	.inst	0x4e287800	// aesimc v0.16b, v0.16b
	.inst	0x4e285a20	// aesd v0.16b, v17.16b
	.inst	0x4e287800	// aesimc v0.16b, v0.16b
	.inst	0x4e285a40	// aesd v0.16b, v18.16b
	.inst	0x4e287800	// aesimc v0.16b, v0.16b
	.inst	0x4e285a60	// aesd v0.16b, v19.16b
	.inst	0x4e287800	// aesimc v0.16b, v0.16b
	.inst	0x4e285a80	// aesd v0.16b, v20.16b
	eor	v0.16b, v0.16b, v1.16b
	str	q0, [x1, #16]
	ret
	.size	aes128_roundtrip, .-aes128_roundtrip

	.globl	sha256_abc
	.type	sha256_abc, %function
sha256_abc:                     ;! void(ptr, ptr, ptr)
	ldr	q6, [x1, #256]
	ldr	q7, [x1, #272]
	ld1	{v16.16b, v17.16b, v18.16b, v19.16b}, [x0]
	rev32	v16.16b, v16.16b
	rev32	v17.16b, v17.16b
	rev32	v18.16b, v18.16b
	rev32	v19.16b, v19.16b
	orr	v20.16b, v16.16b, v16.16b
	.inst	0x5e282a34	// sha256su0 v20.4s, v17.4s
	.inst	0x5e136254	// sha256su1 v20.4s, v18.4s, v19.4s
	orr	v21.16b, v17.16b, v17.16b
	.inst	0x5e282a55	// sha256su0 v21.4s, v18.4s
	.inst	0x5e146275	// sha256su1 v21.4s, v19.4s, v20.4s
	orr	v22.16b, v18.16b, v18.16b
	.inst	0x5e282a76	// sha256su0 v22.4s, v19.4s
	.inst	0x5e156296	// sha256su1 v22.4s, v20.4s, v21.4s
	orr	v23.16b, v19.16b, v19.16b
	.inst	0x5e282a97	// sha256su0 v23.4s, v20.4s
	.inst	0x5e1662b7	// sha256su1 v23.4s, v21.4s, v22.4s
	orr	v24.16b, v20.16b, v20.16b
	.inst	0x5e282ab8	// sha256su0 v24.4s, v21.4s
	.inst	0x5e1762d8	// sha256su1 v24.4s, v22.4s, v23.4s
	orr	v25.16b, v21.16b, v21.16b
	.inst	0x5e282ad9	// sha256su0 v25.4s, v22.4s
	.inst	0x5e1862f9	// sha256su1 v25.4s, v23.4s, v24.4s
	orr	v26.16b, v22.16b, v22.16b
	.inst	0x5e282afa	// sha256su0 v26.4s, v23.4s
	.inst	0x5e19631a	// sha256su1 v26.4s, v24.4s, v25.4s
	orr	v27.16b, v23.16b, v23.16b
	.inst	0x5e282b1b	// sha256su0 v27.4s, v24.4s
	.inst	0x5e1a633b	// sha256su1 v27.4s, v25.4s, v26.4s
	orr	v28.16b, v24.16b, v24.16b
	.inst	0x5e282b3c	// sha256su0 v28.4s, v25.4s
	.inst	0x5e1b635c	// sha256su1 v28.4s, v26.4s, v27.4s
	orr	v29.16b, v25.16b, v25.16b
	.inst	0x5e282b5d	// sha256su0 v29.4s, v26.4s
	.inst	0x5e1c637d	// sha256su1 v29.4s, v27.4s, v28.4s
	orr	v30.16b, v26.16b, v26.16b
	.inst	0x5e282b7e	// sha256su0 v30.4s, v27.4s
	.inst	0x5e1d639e	// sha256su1 v30.4s, v28.4s, v29.4s
	orr	v31.16b, v27.16b, v27.16b
	.inst	0x5e282b9f	// sha256su0 v31.4s, v28.4s
	.inst	0x5e1e63bf	// sha256su1 v31.4s, v29.4s, v30.4s
	orr	v0.16b, v6.16b, v6.16b
	orr	v1.16b, v7.16b, v7.16b
	orr	v4.16b, v0.16b, v0.16b
	ldr	q2, [x1, #0]
	add	v3.4s, v16.4s, v2.4s
	.inst	0x5e034020	// sha256h q0, q1, v3.4s
	.inst	0x5e035081	// sha256h2 q1, q4, v3.4s
	orr	v4.16b, v0.16b, v0.16b
	ldr	q2, [x1, #16]
	add	v3.4s, v17.4s, v2.4s
	.inst	0x5e034020	// sha256h q0, q1, v3.4s
	.inst	0x5e035081	// sha256h2 q1, q4, v3.4s
	orr	v4.16b, v0.16b, v0.16b
	ldr	q2, [x1, #32]
	add	v3.4s, v18.4s, v2.4s
	.inst	0x5e034020	// sha256h q0, q1, v3.4s
	.inst	0x5e035081	// sha256h2 q1, q4, v3.4s
	orr	v4.16b, v0.16b, v0.16b
	ldr	q2, [x1, #48]
	add	v3.4s, v19.4s, v2.4s
	.inst	0x5e034020	// sha256h q0, q1, v3.4s
	.inst	0x5e035081	// sha256h2 q1, q4, v3.4s
	orr	v4.16b, v0.16b, v0.16b
	ldr	q2, [x1, #64]
	add	v3.4s, v20.4s, v2.4s
	.inst	0x5e034020	// sha256h q0, q1, v3.4s
	.inst	0x5e035081	// sha256h2 q1, q4, v3.4s
	orr	v4.16b, v0.16b, v0.16b
	ldr	q2, [x1, #80]
	add	v3.4s, v21.4s, v2.4s
	.inst	0x5e034020	// sha256h q0, q1, v3.4s
	.inst	0x5e035081	// sha256h2 q1, q4, v3.4s
	orr	v4.16b, v0.16b, v0.16b
	ldr	q2, [x1, #96]
	add	v3.4s, v22.4s, v2.4s
	.inst	0x5e034020	// sha256h q0, q1, v3.4s
	.inst	0x5e035081	// sha256h2 q1, q4, v3.4s
	orr	v4.16b, v0.16b, v0.16b
	ldr	q2, [x1, #112]
	add	v3.4s, v23.4s, v2.4s
	.inst	0x5e034020	// sha256h q0, q1, v3.4s
	.inst	0x5e035081	// sha256h2 q1, q4, v3.4s
	orr	v4.16b, v0.16b, v0.16b
	ldr	q2, [x1, #128]
	add	v3.4s, v24.4s, v2.4s
	.inst	0x5e034020	// sha256h q0, q1, v3.4s
	.inst	0x5e035081	// sha256h2 q1, q4, v3.4s
	orr	v4.16b, v0.16b, v0.16b
	ldr	q2, [x1, #144]
	add	v3.4s, v25.4s, v2.4s
	.inst	0x5e034020	// sha256h q0, q1, v3.4s
	.inst	0x5e035081	// sha256h2 q1, q4, v3.4s
	orr	v4.16b, v0.16b, v0.16b
	ldr	q2, [x1, #160]
	add	v3.4s, v26.4s, v2.4s
	.inst	0x5e034020	// sha256h q0, q1, v3.4s
	.inst	0x5e035081	// sha256h2 q1, q4, v3.4s
	orr	v4.16b, v0.16b, v0.16b
	ldr	q2, [x1, #176]
	add	v3.4s, v27.4s, v2.4s
	.inst	0x5e034020	// sha256h q0, q1, v3.4s
	.inst	0x5e035081	// sha256h2 q1, q4, v3.4s
	orr	v4.16b, v0.16b, v0.16b
	ldr	q2, [x1, #192]
	add	v3.4s, v28.4s, v2.4s
	.inst	0x5e034020	// sha256h q0, q1, v3.4s
	.inst	0x5e035081	// sha256h2 q1, q4, v3.4s
	orr	v4.16b, v0.16b, v0.16b
	ldr	q2, [x1, #208]
	add	v3.4s, v29.4s, v2.4s
	.inst	0x5e034020	// sha256h q0, q1, v3.4s
	.inst	0x5e035081	// sha256h2 q1, q4, v3.4s
	orr	v4.16b, v0.16b, v0.16b
	ldr	q2, [x1, #224]
	add	v3.4s, v30.4s, v2.4s
	.inst	0x5e034020	// sha256h q0, q1, v3.4s
	.inst	0x5e035081	// sha256h2 q1, q4, v3.4s
	orr	v4.16b, v0.16b, v0.16b
	ldr	q2, [x1, #240]
	add	v3.4s, v31.4s, v2.4s
	.inst	0x5e034020	// sha256h q0, q1, v3.4s
	.inst	0x5e035081	// sha256h2 q1, q4, v3.4s
	add	v0.4s, v0.4s, v6.4s
	add	v1.4s, v1.4s, v7.4s
	stp	q0, q1, [x2]
	ret
	.size	sha256_abc, .-sha256_abc

	.globl	clmul2
	.type	clmul2, %function
clmul2:                         ;! void(ptr, ptr)
	ld2	{v0.2d, v1.2d}, [x1]
	.inst	0x0ee1e002	// pmull v2.1q, v0.1d, v1.1d
	.inst	0x4ee1e003	// pmull2 v3.1q, v0.2d, v1.2d
	stp	q2, q3, [x0]
	ret
	.size	clmul2, .-clmul2

	.globl	xor16
	.type	xor16, %function
xor16:                          ;! void(ptr, ptr)
	ldr	q0, [x1]
	ldr	q1, [x1, #16]
	.inst	0x6e211c04	// eor v4.16b, v0.16b, v1.16b
	.inst	0x4e218405	// add v5.16b, v0.16b, v1.16b
	stp	q4, q5, [x0]
	ret
	.size	xor16, .-xor16
	.section	.note.GNU-stack,"",@progbits
