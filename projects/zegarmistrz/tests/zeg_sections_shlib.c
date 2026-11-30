// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
// Test: section-label registration across MULTIPLE modules. zeg_sections_
// shlib_helper.so carries its own .zegarmistrz_* sections and is mapped by
// the guest ld.so at runtime; this main binary carries its own too. The
// legs:
//
//   ok   poison via the .so, unpoison via the .so, read via the .so, then
//        poison + unpoison via THIS binary's own header entries around a
//        write, and finally unpoison-int64 a checksum in the main binary ->
//        prints "shlib-zeg-ok". Both modules' registrations are exercised.
//   fault poison via the .so and READ via the .so: the load faults inside
//        the shared object (cannot-load) -> exit 139 + core. Proves the
//        .so's section entries were really registered (the poison reached
//        the emulator) and that the poison fired from the .so's own group.
//
// Natively both legs are no-ops and print their ok lines.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "zegarmistrz.h"

extern void zeg_so_poison(volatile char* buf, unsigned long long n);
extern void zeg_so_unpoison(volatile char* buf, unsigned long long n);
extern char zeg_so_read(volatile char* buf);

static volatile char buf[64];

int main(int argc, char** argv) {
    const char* which = argc > 1 ? argv[1] : "";
    if (strcmp(which, "fault") == 0) {
        zeg_so_poison(buf, sizeof(buf)); // poison from the .so's own entries
        char c = zeg_so_read(buf);       // must fault (cannot-load)
        (void)c;
        write(1, "NOTREACHED\n", 11);
        return 0;
    }
    if (strcmp(which, "ok") == 0) {
        zeg_so_poison(buf, sizeof(buf));
        zeg_so_unpoison(buf, sizeof(buf));
        if (zeg_so_read(buf) != 0)
            return 1; // buf is zero-initialized; a nonzero read is a bug
        // This binary's own section entries, independent of the .so's.
        zegarmistrz_poison_range((void*)buf, sizeof(buf),
                                 ZEGARMISTRZ_POISON_CANNOT_LOAD |
                                     ZEGARMISTRZ_POISON_CANNOT_STORE);
        zegarmistrz_unpoison_range((void*)buf, sizeof(buf));
        buf[0] = 'k';
        if (buf[0] != 'k')
            return 2;
        // And the one-GPR unpoison-int64, in the main binary.
        unsigned long long v = zegarmistrz_unpoison_int64(7);
        if (v != 7)
            return 3;
        write(1, "shlib-zeg-ok\n", 13);
        return 0;
    }
    return 2;
}
