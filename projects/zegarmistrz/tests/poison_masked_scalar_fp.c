// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
// Test: EVEX masked scalar FP memory source (doc 4.7) -- poison a slot with
// CANNOT_VAR_TIME_OP, then KMOVW the tainted value into an opmask register
// (the taint propagates into the k-register sidecar exactly like
// poison_vt_kmask), and use it as the write mask of a masked scalar FP op
// with a MEMORY source (vaddss xmm{k1}, xmm, m32 -- the hand-rolled T1S
// load in exec_evex_fp): the mask decides whether the operand is touched,
// so the op has data-dependent timing -> guest fault with the var-time
// reason + core dump in every mode. The mask VALUE is zero (no lane
// enabled) and the source bytes are clean: the fault must come from the
// tainted mask register alone, exactly like the packed {k}-masked load
// (poison_vt_kmask) and the vmovss/vmovsd {k} load form. Basic asm passes
// the {k1} brace decoration through to the assembler verbatim
// (extended-asm templates would strip it as a gcc dialect marker, see
// shufpd_sdm.c).
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

static uint64_t magic(uint64_t op, void* ptr, size_t size, uint64_t flags) {
    return ((uint64_t (*)(uint64_t, void*, size_t, uint64_t))0x1410141014101410ULL)(
        op, ptr, size, flags);
}

static volatile uint64_t slot = 0;
__attribute__((used)) static volatile float fmem = 1.5f;
__attribute__((used)) static volatile float facc[4];

int main(void) {
    // Poison CANNOT_VAR_TIME_OP only (flag 64, the doc 4.7 dimension).
    magic(1, (void*)&slot, sizeof(slot), 64u);
    // Masked scalar FP memory source with the tainted k1: doc 4.7 ->
    // guest error. slot is 0, so k1 has no enabled lane, and fmem is clean
    // data: only the tainted mask register can fault. The guest encodes
    // exactly VADDSS m32{k1}: 62 f1 6e 09 58, EVEX.128.F2.MA6.W0 with the
    // merging mask in k1 and the source in memory.
    __asm__ volatile(
        "movq slot(%rip), %rax\n\t"     // tainted slot value -> GPR
        "kmovw %eax, %k1\n\t"           // GPR taint -> k-register sidecar
        "vmovaps facc(%rip), %xmm2\n\t" // SRC1 (clean)
        "vmovaps facc(%rip), %xmm0\n\t" // DEST prefill (clean)
        "vaddss fmem(%rip), %xmm2, %xmm0{%k1}\n\t");
    write(1, "NOTREACHED\n", 11);
    return 0;
}