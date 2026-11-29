 .text
.globl _start

// VPACKUSDW / PACKUSDW (SSE4.1): signed-dword -> unsigned-word saturation
// with the SDM per-128-bit-lane restart (each lane packs its own src1-lane
// and src2-lane halves; the emulator used to pack whole registers --
// crypto_encode/653xfreeze3's ref build hits this at -mavx2 via
// vpackusdw %ymm1,%ymm0,%ymm0).  Saturation edges: 0..65535 pass through,
// < 0 -> 0x0000, > 65535 -> 0xffff, per lane.

_start:
  // ymm4 = dwords 1..4 (low lane), 17..20 (high lane)
  leaq d1(%rip), %rax
  vmovdqu (%rax), %ymm4
  // ymm5 = dwords 33..36 (low lane), 49..52 (high lane)
  leaq d2(%rip), %rax
  vmovdqu (%rax), %ymm5

  // VEX.256 reg-reg (the bug shape): no saturation on this data, the
  // per-lane interleave is visible word-for-word
  vpackusdw %ymm5, %ymm4, %ymm6
  // dst == src1
  vpackusdw %ymm5, %ymm4, %ymm4

  // hard saturation edges per lane: 0x80000000 (-2^31) -> 0x0000,
  // 0x7fffffff -> 0xffff, 0x00010000 (65536) -> 0xffff, 0x0000ffff ->
  // 0xffff, 0xffffffff (-1) -> 0x0000, 0x00010001 -> 0xffff
  leaq dsat1(%rip), %rax
  vmovdqu (%rax), %ymm1
  leaq dsat2(%rip), %rax
  vmovdqu (%rax), %ymm2
  vpackusdw %ymm2, %ymm1, %ymm3

  // VEX.256 memory source (m256)
  leaq d2(%rip), %rax
  vpackusdw (%rax), %ymm4, %ymm7

  // legacy 128-bit 2-operand form
  leaq d1(%rip), %rax
  vmovdqu (%rax), %xmm1
  leaq d2(%rip), %rax
  vmovdqu (%rax), %xmm2
  packusdw %xmm2, %xmm1
  // VEX.128 reg-reg
  leaq d1(%rip), %rax
  vmovdqu (%rax), %xmm1
  vpackusdw %xmm2, %xmm1, %xmm0
  // VEX.128 memory source
  leaq d2(%rip), %rax
  vpackusdw (%rax), %xmm1, %xmm8

  // legacy memory source
  leaq d1(%rip), %rax
  vmovdqu (%rax), %xmm1
  leaq d2(%rip), %rax
  packusdw (%rax), %xmm1

  nop

/* --- zegarmistrz harness epilogue (not part of the original test) --- */
movq $60, %rax
xorq %rdi, %rdi
syscall

    .section .rodata
    .p2align 5
d1:   .long 1, 2, 3, 4
      .long 17, 18, 19, 20
    .p2align 5
d2:   .long 33, 34, 35, 36
      .long 49, 50, 51, 52
    .p2align 5
dsat1:
      .long 0x80000000, 0x7fffffff, 0x00010000, 0x0000ffff
      .long 0xffffffff, 0x00010001, 0x00000000, 0x00008000
dsat2:
      .long 0x80000001, 0x7ffffffe, 0x00020000, 0x0000fffe
      .long 0xfffffffe, 0x00020002, 0x00000001, 0x00008001
    .section .note.GNU-stack,"",@progbits
