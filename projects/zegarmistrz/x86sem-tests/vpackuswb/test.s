 .text
.globl _start

// VPACKUSWB / PACKUSWB: the SDM restarts the concat(SRC1, SRC2)-then-pack at
// every 128-bit lane boundary (VEX.256: dst[127:0] = pack(src1[127:0],
// src2[127:0]) and dst[255:128] = pack(src1[255:128], src2[255:128]) -- each
// lane packs ITS OWN src1-lane and src2-lane halves).  The emulator used to
// concatenate the two whole registers and then pack, silently mispacking
// every VEX.256 vpack* (found via djb's supercop crypto_encode/653x3: the
// avx implementation's _mm256_packus_epi16 AND the ref build auto-vectorized
// at -mavx2 both hit it).
//
// Data: low-lane words are small and distinct (1..8 / 33..40) so the
// per-lane interleave is visible byte-for-byte, and a second instruction
// exercises every saturation edge (0x8000 -> 0x00, 0x7fff/0x0100 -> 0xff,
// 0x00ff -> 0xff, negatives -> 0x00) per lane.

_start:
  // ymm1 = words 1..8 (low lane), 17..24 (high lane)
  leaq w1(%rip), %rax
  vmovdqu (%rax), %ymm1
  // ymm2 = words 33..40 (low lane), 49..56 (high lane)
  leaq w2(%rip), %rax
  vmovdqu (%rax), %ymm2

  // VEX.256 reg-reg (the bug shape): per-lane pack, no saturation
  vpackuswb %ymm2, %ymm1, %ymm3
  // dst == src1 (the exact djb crypto_encode/653x3 store-loop shape)
  vpackuswb %ymm2, %ymm1, %ymm1

  // saturation edges, per lane: 0x8000, 0x7fff, 0x0100, 0x00ff, negative,
  // 0x0080, 0x0000, 0xffff
  leaq wsat1(%rip), %rax
  vmovdqu (%rax), %ymm4
  leaq wsat2(%rip), %rax
  vmovdqu (%rax), %ymm5
  vpackuswb %ymm5, %ymm4, %ymm6

  // VEX.256 memory source (m256)
  leaq w2(%rip), %rax
  vpackuswb (%rax), %ymm1, %ymm7

  // legacy 128-bit 2-operand form
  leaq w1(%rip), %rax
  vmovdqu (%rax), %xmm1
  leaq w2(%rip), %rax
  vmovdqu (%rax), %xmm2
  packuswb %xmm2, %xmm1
  // VEX.128 reg-reg
  leaq w1(%rip), %rax
  vmovdqu (%rax), %xmm1
  vpackuswb %xmm2, %xmm1, %xmm0
  // VEX.128 memory source (m128)
  leaq w2(%rip), %rax
  vpackuswb (%rax), %xmm1, %xmm8

  // legacy memory source (m128 for the xmm form)
  leaq w1(%rip), %rax
  vmovdqu (%rax), %xmm1
  leaq w2(%rip), %rax
  packuswb (%rax), %xmm1

  nop

/* --- zegarmistrz harness epilogue (not part of the original test) --- */
movq $60, %rax
xorq %rdi, %rdi
syscall

    .section .rodata
    .p2align 5
w1:   .word 1, 2, 3, 4, 5, 6, 7, 8
      .word 17, 18, 19, 20, 21, 22, 23, 24
    .p2align 5
w2:   .word 33, 34, 35, 36, 37, 38, 39, 40
      .word 49, 50, 51, 52, 53, 54, 55, 56
    .p2align 5
wsat1:
      .word 0x8000, 0x7fff, 0x0100, 0x00ff, 0x8100, 0xfd00, 0x0000, 0x0101
      .word 0x0001, 0x0200, 0xff00, 0x0080, 0x0102, 0xffff, 0x0002, 0x0003
wsat2:
      .word 0x8001, 0x7ffe, 0x0200, 0x00fe, 0x8200, 0xfc00, 0x0001, 0x0203
      .word 0x0004, 0x0300, 0xfe00, 0x0081, 0x0204, 0xfffe, 0x0005, 0x0006
    .section .note.GNU-stack,"",@progbits
