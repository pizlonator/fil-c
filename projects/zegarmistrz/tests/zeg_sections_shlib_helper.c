// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
// Helper for the zeg-sections-shlib case: built as a shared library that
// the guest ld.so maps at runtime (one file-backed mmap per PT_LOAD, which
// is where the emulator registers a module's .zegarmistrz_* sections).
// This .so carries its OWN poison/unpoison section entries, distinct from
// the main binary's: the pair proves multi-module section registration --
// both modules' sections are scanned and each module's groups fire
// independently.
#include <stddef.h>
#include <stdint.h>

#include "zegarmistrz.h"

__attribute__((noinline)) void zeg_so_poison(volatile char* buf, size_t n) {
    zegarmistrz_poison_range((void*)buf, n, ZEGARMISTRZ_POISON_CANNOT_LOAD);
}

__attribute__((noinline)) void zeg_so_unpoison(volatile char* buf, size_t n) {
    zegarmistrz_unpoison_range((void*)buf, n);
}

__attribute__((noinline)) char zeg_so_read(volatile char* buf) {
    return buf[0]; // faults while the .so's poison is on (cannot-load)
}
