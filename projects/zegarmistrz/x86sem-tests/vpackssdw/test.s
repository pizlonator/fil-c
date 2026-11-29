 .text
.globl _start

// VPACKSSDW / PACKSSDW: signed-dword -> signed-word saturation with the SDM
// per-128-bit-lane restart (each lane packs its own src1-lane and src2-lane
// halves; the emulator used to pack whole registers).  Saturation edges:
// -32768..32767 pass through, < -32768 -> 0x8000, > 32767 -> 0x7fff, per
// lane.

_start:
  // ymm4 = dwords -8..-5 (low lane), 32000..32003 (high lane)
  leaq d1(%rip), %rax
  vmovdqu (%rax), %ymm4
  // ymm5 = dwords 5..8 (low lane), -32000..-31997 (high lane)
  leaq d2(%rip), %rax
  vmovdqu (%rax), %ymm5

  // VEX.256 reg-reg (the bug shape)
  vpackssdw %ymm5, %ymm4, %ymm6
  // dst == src1
  vpackssdw %ymm5, %ymm4, %ymm4

  // hard saturation edges per lane: 0x80000000 -> 0x8000, 0x7fffffff ->
  // 0x7fff, 0x00008000 (32768) -> 0x7fff, 0xffff8000 (-32768) -> 0x8000,
  // 0xffff7fff (-32769) -> 0x8000, 0x00007fff (32767) -> 0x7fff
  leaq dsat1(%rip), %rax
  vmovdqu (%rax), %ymm1
  leaq dsat2(%rip), %rax
  vmovdqu (%rax), %ymm2
  vpackssdw %ymm2, %ymm1, %ymm3

  // VEX.256 memory source (m256)
  leaq d2(%rip), %rax
  vpackssdw (%rax), %ymm4, %ymm7

  // legacy 128-bit 2-operand form
  leaq d1(%rip), %rax
  vmovdqu (%rax), %xmm1
  leaq d2(%rip), %rax
  vmovdqu (%rax), %xmm2
  packssdw %xmm2, %xmm1
  // VEX.128 reg-reg
  leaq d1(%rip), %rax
  vmovdqu (%rax), %xmm1
  vpackssdw %xmm2, %xmm1, %xmm0
  // VEX.128 memory source
  leaq d2(%rip), %rax
  vpackssdw (%rax), %xmm1, %xmm8

  // legacy memory source
  leaq d1(%rip), %rax
  vmovdqu (%rax), %xmm1
  leaq d2(%rip), %rax
  packssdw (%rax), %xmm1

  nop

/* --- zegarmistrz harness epilogue (not part of the original test) --- */
movq $60, %rax
xorq %rdi, %rdi
syscall

    .section .rodata
    .p2align 5
d1:   .long -8, -7, -6, -5
      .long 32000, 32001, 32002, 32003
    .p2align 5
d2:   .long 5, 6, 7, 8
      .long -32000, -31999, -31998, -31997
    .p2align 5
dsat1:
      .long 0x80000000, 0x7fffffff, 0x00008000, 0xffff8000
      .long 0xffff7fff, 0x00007fff, 0x00000000, 0x00010000
dsat2:
      .long 0x80000001, 0x7ffffffe, 0x00008001, 0xffff8001
      .long 0xffff7ffe, 0x00007ffe, 0x00000001, 0x00020000
    .section .note.GNU-stack,"",@progbits
