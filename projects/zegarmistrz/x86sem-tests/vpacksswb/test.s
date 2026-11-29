 .text
.globl _start

// VPACKSSWB / PACKSSWB: signed-word -> signed-byte saturation with the SDM
// per-128-bit-lane restart (each lane packs its own src1-lane and src2-lane
// halves; the emulator used to pack whole registers).  Saturation edges:
// -128..127 pass through, < -128 -> 0x80, > 127 -> 0x7f, per lane.

_start:
  // ymm1 = words -8..-1 (low lane), 120..127 (high lane)
  leaq w1(%rip), %rax
  vmovdqu (%rax), %ymm1
  // ymm2 = words 1..8 (low lane), -120..-113 (high lane)
  leaq w2(%rip), %rax
  vmovdqu (%rax), %ymm2

  // VEX.256 reg-reg (the bug shape)
  vpacksswb %ymm2, %ymm1, %ymm3
  // dst == src1
  vpacksswb %ymm2, %ymm1, %ymm1

  // hard saturation edges per lane: 0x8000 (-32768) -> 0x80, 0x7fff (32767)
  // -> 0x7f, 0x0080 (128) -> 0x7f, 0x00ff (255) -> 0x7f, 0xff80 (-128) ->
  // 0x80, 0xff7f (-129) -> 0x80, 0x007f (127) -> 0x7f, 0x0000 -> 0x00
  leaq wsat1(%rip), %rax
  vmovdqu (%rax), %ymm4
  leaq wsat2(%rip), %rax
  vmovdqu (%rax), %ymm5
  vpacksswb %ymm5, %ymm4, %ymm6

  // VEX.256 memory source (m256)
  leaq w2(%rip), %rax
  vpacksswb (%rax), %ymm1, %ymm7

  // legacy 128-bit 2-operand form
  leaq w1(%rip), %rax
  vmovdqu (%rax), %xmm1
  leaq w2(%rip), %rax
  vmovdqu (%rax), %xmm2
  packsswb %xmm2, %xmm1
  // VEX.128 reg-reg
  leaq w1(%rip), %rax
  vmovdqu (%rax), %xmm1
  vpacksswb %xmm2, %xmm1, %xmm0
  // VEX.128 memory source
  leaq w2(%rip), %rax
  vpacksswb (%rax), %xmm1, %xmm8

  // legacy memory source
  leaq w1(%rip), %rax
  vmovdqu (%rax), %xmm1
  leaq w2(%rip), %rax
  packsswb (%rax), %xmm1

  nop

/* --- zegarmistrz harness epilogue (not part of the original test) --- */
movq $60, %rax
xorq %rdi, %rdi
syscall

    .section .rodata
    .p2align 5
w1:   .word -8, -7, -6, -5, -4, -3, -2, -1
      .word 120, 121, 122, 123, 124, 125, 126, 127
    .p2align 5
w2:   .word 1, 2, 3, 4, 5, 6, 7, 8
      .word -120, -119, -118, -117, -116, -115, -114, -113
    .p2align 5
wsat1:
      .word 0x8000, 0x7fff, 0x0080, 0x00ff, 0xff80, 0xff7f, 0x007f, 0x0000
      .word 0x8100, 0x7e00, 0x0100, 0x0101, 0xfe00, 0xfeff, 0x0081, 0xffff
wsat2:
      .word 0x8002, 0x7ffd, 0x0082, 0x00fd, 0xff82, 0xff81, 0x007e, 0x0001
      .word 0x8200, 0x7d00, 0x0200, 0x0201, 0xfd00, 0xfdff, 0x0082, 0xfffe
    .section .note.GNU-stack,"",@progbits
