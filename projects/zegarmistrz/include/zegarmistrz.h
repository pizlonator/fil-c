// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions
// are met:
// 1. Redistributions of source code must retain the above copyright
//    notice, this list of conditions and the following disclaimer.
// 2. Redistributions in binary form must reproduce the above copyright
//    notice, this list of conditions and the following disclaimer in the
//    documentation and/or other materials provided with the distribution.
//
// THIS SOFTWARE IS PROVIDED BY FILIP PIZLO ``AS IS'' AND ANY
// EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
// PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL FILIP PIZLO OR
// CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
// EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
// PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
// PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
// OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
// (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

// zegarmistrz guest client library (header-only C).
//
// Host calls are issued with LABELED INSTRUCTIONS, not with a magic call
// target: next to the instruction that carries a request, the snippets
// below emit a 4-byte little-endian back-reference in an ELF section named
// ".zegarmistrz_<request>" (SHT_PROGBITS, SHF_ALLOC|SHF_GNU_RETAIN, align
// 4) holding `insn_addr - entry_addr`. The assembler/linker resolve that
// difference statically, so it works unchanged in no-PIE executables, PIE
// executables, and shared objects alike. The labeled instruction itself is
// a no-op (a `movq %qN,%qN` self-move, or the `xorl %kN,%kN` self-xor for
// the is-in probe), so native execution is exactly what it would be without
// this header.
//
// zegarmistrz scans the .zegarmistrz_* sections of every module it maps
// (main executable, interpreter, and everything the guest ld.so maps) and
// fires a request when a labeled instruction executes. Requests that take
// multiple arguments are N consecutive self-moves per invocation; the
// emulator fires the group once, at its last self-move, reading every
// argument register:
//
//   .zegarmistrz_poison_range    3 self-moves (ptr, size, flags): poison
//                                each byte of [ptr, ptr+size) with the
//                                flags bitmask (see the ZEGARMISTRZ_POISON_*
//                                bits).
//   .zegarmistrz_unpoison_range  2 self-moves (ptr, size): unpoison
//                                [ptr, ptr+size).
//   .zegarmistrz_declassify      1 self-move (x): the register loses its
//                                taint (its value is untouched) -- the
//                                one-GPR form of unpoisoning a value that
//                                never lived in memory (a checksum, a
//                                decrypted key register).
//   .zegarmistrz_is_in           1 self-xor (xorl %kN,%kN): the emulator
//                                produces 1 in the register instead of the
//                                hardware's 0. That is the whole presence
//                                story: there is no CPUID vendor string or
//                                hypervisor leaf any more -- CPUID passes
//                                the host's leaves through unchanged, and
//                                is_in_zegarmistrz() is true exactly when
//                                the emulator is executing the guest.
//
// Under Fil-C (i.e. when __FILC__ is defined) this same header works
// unchanged: FilPizlonator's inline-assembly checker (see
// llvm/lib/Transforms/Instrumentation/FilPizlonator.cpp) allowlists the
// labeled-snippet pattern exactly as emitted here -- all operands and
// results are integers, pointers are cast to integers before the asm, the
// pushsection...popsection label emission is verbatim, the section name has
// the ".zegarmistrz_" prefix, the self-moves take "+r" register operands
// (the asm returns what it takes), and the only clobbers are the
// clang-standard dirflag/fpsr/flags plus memory for the self-move snippets
// and cc for the self-xor.  Anything that does not match the pattern
// verbatim is rejected by the checker, so the snippets below must not be
// edited casually.

#ifndef ZEGARMISTRZ_H

#define ZEGARMISTRZ_H

#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
#define ZEGARMISTRZ_BOOL bool
#else
#define ZEGARMISTRZ_BOOL _Bool
#endif

// Poisoning flags (poison_range's third self-move); matches the emulator's
// POISON_* bitmask.
#define ZEGARMISTRZ_POISON_CANNOT_LOAD 0x1u
#define ZEGARMISTRZ_POISON_CANNOT_STORE 0x2u
#define ZEGARMISTRZ_POISON_CANNOT_BRANCH 0x4u
#define ZEGARMISTRZ_POISON_CANNOT_INDEX 0x8u
#define ZEGARMISTRZ_POISON_CLEAR_BRANCH_ON_STORE 0x10u
#define ZEGARMISTRZ_POISON_CLEAR_INDEX_ON_STORE 0x20u
#define ZEGARMISTRZ_POISON_CANNOT_VAR_TIME_OP 0x40u
#define ZEGARMISTRZ_POISON_CLEAR_VAR_TIME_OP_ON_STORE 0x80u

// Recommended default poison combo for guarding a secret: imitating
// valgrind's test-the-tests style (catch leak-check bugs in the leak
// checker), poison secrets with BOTH the control-flow (cannot-branch) and
// the address-computation (cannot-index) dimension, so both a branch on the
// secret and an address derived from it fault -- the memcmp-branch style of
// test catches libc-internal leaks (a glibc memcmp over a poisoned buffer
// leaks through its branch chain) that a single-dimension poison misses.
#define ZEGARMISTRZ_POISON_DEFAULT \
    (ZEGARMISTRZ_POISON_CANNOT_BRANCH | ZEGARMISTRZ_POISON_CANNOT_INDEX)

// --- the section-label snippets ------------------------------------------

// Detects zegarmistrz via the .zegarmistrz_is_in labeled self-xor: the
// emulator produces 1 in the register; natively the same xorl yields 0.
// "cc" is clobbered because xorl writes flags (native correctness, and it
// keeps the compiler from assuming anything about them). Not cached: the
// xorl runs on every call.
static inline ZEGARMISTRZ_BOOL is_in_zegarmistrz(void) {
#if defined(__x86_64__) || defined(__amd64__)
    unsigned xi = 0;
    __asm__ __volatile__(
        "0:\n\t"
        ".pushsection .zegarmistrz_is_in,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 0b - .\n\t"
        ".popsection\n\t"
        "xorl %k0, %k0"
        : "+r"(xi)
        :
        : "cc");
    return (ZEGARMISTRZ_BOOL)xi;
#else
    return 0;
#endif
}

// Poison each byte of [ptr, ptr+size) with the flags bitmask
// (ZEGARMISTRZ_POISON_*; ZEGARMISTRZ_POISON_DEFAULT is the recommended
// combo). The three self-moves are one invocation's argument group: the
// emulator fires the request once, at the last self-move, reading all
// three registers. Pointers are cast to integers first: that is what the
// Fil-C inline-assembly checker wants, and it makes no difference for
// yolo C.
static inline void zegarmistrz_poison_range(const void* ptr, size_t size,
                                            unsigned flags) {
#if defined(__x86_64__) || defined(__amd64__)
    unsigned long long p = (unsigned long long)(uintptr_t)ptr;
    unsigned long long s = (unsigned long long)size;
    unsigned long long f = (unsigned long long)flags;
    __asm__ __volatile__(
        "0:\n\t"
        ".pushsection .zegarmistrz_poison_range,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 0b - .\n\t"
        ".popsection\n\t"
        "movq %q0, %q0\n\t"
        "1:\n\t"
        ".pushsection .zegarmistrz_poison_range,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 1b - .\n\t"
        ".popsection\n\t"
        "movq %q1, %q1\n\t"
        "2:\n\t"
        ".pushsection .zegarmistrz_poison_range,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 2b - .\n\t"
        ".popsection\n\t"
        "movq %q2, %q2"
        : "+r"(p), "+r"(s), "+r"(f)
        :
        : "memory");
#else
    (void)ptr;
    (void)size;
    (void)flags;
#endif
}

// Unpoison [ptr, ptr+size). Two self-moves per invocation, fired once at
// the second. No-op when not running under zegarmistrz.
static inline void zegarmistrz_unpoison_range(const void* ptr, size_t size) {
#if defined(__x86_64__) || defined(__amd64__)
    unsigned long long p = (unsigned long long)(uintptr_t)ptr;
    unsigned long long s = (unsigned long long)size;
    __asm__ __volatile__(
        "0:\n\t"
        ".pushsection .zegarmistrz_unpoison_range,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 0b - .\n\t"
        ".popsection\n\t"
        "movq %q0, %q0\n\t"
        "1:\n\t"
        ".pushsection .zegarmistrz_unpoison_range,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 1b - .\n\t"
        ".popsection\n\t"
        "movq %q1, %q1"
        : "+r"(p), "+r"(s)
        :
        : "memory");
#else
    (void)ptr;
    (void)size;
#endif
}

// Declassify one value: the register carrying x loses its taint (its value
// is untouched), so a later branch or address computation on it is legal
// again. Pointers are passed as integers (cast via uintptr_t) -- the
// labeled instruction operates on one 64-bit GPR, and the integer cast is
// what the Fil-C inline-assembly checker wants. Returns x unchanged.
static inline unsigned long long zegarmistrz_declassify(
    unsigned long long x) {
#if defined(__x86_64__) || defined(__amd64__)
    __asm__ __volatile__(
        "0:\n\t"
        ".pushsection .zegarmistrz_declassify,\"aR\"\n\t"
        ".balign 4\n\t"
        ".long 0b - .\n\t"
        ".popsection\n\t"
        "movq %q0, %q0"
        : "+r"(x));
#endif
    return x;
}

#endif // ZEGARMISTRZ_H
