// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
// Test: CPUID passthrough. The emulator reports exactly what the host CPU
// reports (hypervisor leaves included -- there is no vendor identity any
// more), except that features the interpreter cannot execute are hidden
// from leaf 7 (AMX, CET, UINTR, HRESET, AVX-VNNI-INT8). This guest prints
// the leg discriminator ("cpuid-emulated" / "cpuid-native" from
// is_in_zegarmistrz(), i.e. the labeled is-in self-xor) followed by a
// leaf/subleaf sweep, one "leaf=... sub=...: eax=... ebx=... ecx=...
// edx=..." line per probe. The run-tests cpuid-emulated case diffs the
// sweep against the same binary's NATIVE sweep (captured at compile time):
// the lines must be byte-identical. Two groups of bits are masked
// identically in both legs (see mask_unmodelable below): the documented
// interpreter-unmodelable leaf-7 features the emulator deliberately hides,
// and leaf 1's initial APIC ID, which is per-core scheduling state.
// Prints "cpuid-passthrough-ok" at the end and exits 0 in both legs.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "zegarmistrz.h"

static void do_cpuid(unsigned leaf, unsigned sub, unsigned* a, unsigned* b,
                     unsigned* c, unsigned* d) {
    __asm__ __volatile__("cpuid"
                         : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                         : "a"(leaf), "c"(sub));
}

// Applied identically in both legs so the sweeps match byte-for-byte:
//
// 1. The emulator's documented leaf-7 masking of interpreter-unmodelable
//    features (see decode_exec.cpp exec_cpuid): AMX (tile) state, CET,
//    UINTR, HRESET, AVX-VNNI-INT8, AMX-FP16. The emulator deliberately
//    hides those bits and the host may advertise them.
// 2. Leaf 1's initial APIC ID (EBX bits 31-24): per-core scheduling state
//    (the two legs run on whichever cores the host picks), not a value the
//    passthrough contract is about, so both legs mask it.
static void mask_unmodelable(unsigned leaf, unsigned sub, unsigned* a,
                             unsigned* b, unsigned* c, unsigned* d) {
    if (leaf == 1) {
        *b &= ~(0xffu << 24); /* initial APIC ID: scheduling-dependent */
    }
    if (leaf == 7 && sub == 0) {
        *b &= ~((1u << 24) | (1u << 25)); /* AMX-BF16, AMX-TILE */
        *d &= ~((1u << 3) | (1u << 4) | (1u << 5)); /* AMX-INT8, AVX-VNNI-INT8, AMX-FP16 */
    }
    if (leaf == 7 && sub == 1) {
        *a &= ~((1u << 3) | (1u << 4) | (1u << 5) | (1u << 21) | (1u << 22));
    }
    (void)c;
}

static void sweep(unsigned leaf, unsigned sub) {
    unsigned a, b, c, d;
    do_cpuid(leaf, sub, &a, &b, &c, &d);
    mask_unmodelable(leaf, sub, &a, &b, &c, &d);
    printf("leaf=%08x sub=%08x: eax=%08x ebx=%08x ecx=%08x edx=%08x\n", leaf,
           sub, a, b, c, d);
}

int main(void) {
    if (is_in_zegarmistrz())
        printf("cpuid-emulated\n");
    else
        printf("cpuid-native\n");

    // The standard leaves plus the hypervisor range: all pure passthrough.
    sweep(0u, 0u);
    sweep(1u, 0u);
    sweep(2u, 0u);
    sweep(7u, 0u);
    sweep(7u, 1u);
    sweep(0x80000000u, 0u);
    sweep(0x80000001u, 0u);
    sweep(0x80000002u, 0u);
    sweep(0x40000000u, 0u);
    sweep(0x40000001u, 0u);
    sweep(0x40000002u, 0u);

    // Light sanity: the processor leaves must look like a processor (this
    // is not the differential -- the case diffs the sweep native vs
    // emulated -- just a tripwire against returning all-zero junk).
    unsigned a, b, c, d;
    do_cpuid(0u, 0u, &a, &b, &c, &d);
    if (a < 1)
        return 2;
    char vendor[13];
    memcpy(vendor, &b, 4);
    memcpy(vendor + 4, &c, 4);
    memcpy(vendor + 8, &d, 4);
    vendor[12] = '\0';
    if (!strcmp(vendor, "Zegarmistrz"))
        return 3; // no vendor identity any more: this must never match

    printf("cpuid-passthrough-ok\n");
    return 0;
}
