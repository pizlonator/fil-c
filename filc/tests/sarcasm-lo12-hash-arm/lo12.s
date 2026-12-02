/* The `#:lo12:` spelling of the adrp+add :lo12: pair (the `#` immediate
   introducer before the reloc decoration). gas accepts both spellings and they
   name the same operand; OpenSSL's arm64 perlasm emits the `#` form
   (`add x3,x3,#:lo12:.Lrcon` in the constant-table pairs), so sarcasm must
   parse it to exactly the operand the bare `:lo12:` spelling produces and seed
   the pair the same way. Covers: the plain `#` pair, the `#` offset reference
   (#:lo12:sym+8), an immediate displacement on top, pointer arithmetic, one
   table used from TWO functions, and multiple tables in one file. Mirrors
   sarcasm-global-rodata-arm-att (the bare spelling). */
	.section	.rodata
	.type	t1, %object
	.size	t1, 16
	.align	3
t1:
	.quad	0x0123456789abcdef, 0xfedcba9876543210
	.type	t2, %object
	.size	t2, 24
	.align	2
t2:
	.word	100, 200, 300, 400
t2_mid:
	.word	500, 600
	.type	t3, %object
	.size	t3, 16
	.align	3
t3:
	.quad	77, 88

	.text
	.globl	load_first
	.type	load_first, %function
load_first:                     ;! long()
	adrp	x1, t1
	add	x1, x1, #:lo12:t1
	ldr	x0, [x1]
	ret
	.size	load_first, .-load_first
	.globl	load_second
	.type	load_second, %function
load_second:                    ;! long()
	adrp	x1, t1+8
	add	x1, x1, #:lo12:t1+8
	ldr	x0, [x1]
	ret
	.size	load_second, .-load_second
	.globl	load_imm
	.type	load_imm, %function
load_imm:                       ;! long()
	adrp	x1, t1
	add	x1, x1, #:lo12:t1
	ldr	x0, [x1, #8]
	ret
	.size	load_imm, .-load_imm
	.globl	load_arith
	.type	load_arith, %function
load_arith:                     ;! long()
	adrp	x1, t1
	add	x1, x1, #:lo12:t1
	add	x2, x1, #8
	ldr	x0, [x2]
	ret
	.size	load_arith, .-load_arith
	.globl	load_diff_dest
	.type	load_diff_dest, %function
load_diff_dest:                 ;! long()
	adrp	x1, t1
	add	x2, x1, #:lo12:t1
	ldr	x0, [x2]
	ret
	.size	load_diff_dest, .-load_diff_dest
	.globl	load_t2
	.type	load_t2, %function
load_t2:                        ;! long()
	adrp	x1, t2
	add	x2, x1, #:lo12:t2
	ldr	w0, [x2, #4]
	ret
	.size	load_t2, .-load_t2
	.globl	load_t2_mid
	.type	load_t2_mid, %function
load_t2_mid:                    ;! long()
	adrp	x1, t2_mid
	add	x1, x1, #:lo12:t2_mid
	ldr	w0, [x1]
	ret
	.size	load_t2_mid, .-load_t2_mid
	.globl	load_t2_sum
	.type	load_t2_sum, %function
load_t2_sum:                    ;! long()
	adrp	x1, t2
	add	x1, x1, #:lo12:t2
	ldr	w2, [x1]
	ldr	w3, [x1, #4]
	ldr	w4, [x1, #8]
	ldr	w5, [x1, #12]
	ldr	w6, [x1, #16]
	ldr	w7, [x1, #20]
	add	w0, w2, w3
	add	w0, w0, w4
	add	w0, w0, w5
	add	w0, w0, w6
	add	w0, w0, w7
	ret
	.size	load_t2_sum, .-load_t2_sum
	.globl	load_t3
	.type	load_t3, %function
load_t3:                        ;! long()
	adrp	x1, t3
	add	x1, x1, #:lo12:t3
	ldr	x0, [x1]
	ret
	.size	load_t3, .-load_t3
	.globl	load_t3_2
	.type	load_t3_2, %function
load_t3_2:                      ;! long()
	adrp	x1, t3+8
	add	x1, x1, #:lo12:t3+8
	ldr	x0, [x1]
	ret
	.size	load_t3_2, .-load_t3_2
	.section	.note.GNU-stack,"",@progbits