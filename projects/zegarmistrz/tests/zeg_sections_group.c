// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
// Test: the multi-argument poison/unpoison groups -- ONE section label per
// invocation, pointing at the first of three consecutive labeled self-moves
// per poison_range invocation (ptr, size, flags) and two per unpoison_range
// (ptr, size), with the whole request fired exactly once at the group's
// FIRST self-move, reading every argument register. The legs pin the
// argument plumbing to slot order with a range that sits strictly inside
// the buffer:
//
//   ok          poison [buf+8, buf+24) cannot-load; load buf[0] (outside,
//               must NOT fault); unpoison [buf+8, buf+24); load buf[16]
//               (fine) -> prints "group-ok". A ptr/size slot swap would
//               poison from the size register's value (16) upward and hit
//               buf[0], faulting this leg.
//   fault-load  poison [buf+8, buf+24) cannot-load; load buf[16] -> fault
//               (cannot-load). A flags/size slot swap would poison with the
//               flags register as the size and this load would survive.
//   fault-store poison [buf+8, buf+24) cannot-STORE; store buf[16] -> fault
//               (cannot-store): the flags register (third self-move) really
//               carried the CANNOT_STORE bit.
//
// All faulting legs are emulator-only (exit 139 + core); natively every leg
// is a no-op chain and prints its ok line.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "zegarmistrz.h"

static volatile char buf[64];

int main(int argc, char** argv) {
    const char* which = argc > 1 ? argv[1] : "";
    memset((void*)buf, '.', sizeof(buf));
    if (strcmp(which, "ok") == 0) {
        zegarmistrz_poison_range((void*)(buf + 8), 16,
                                 ZEGARMISTRZ_POISON_CANNOT_LOAD);
        char c = buf[0]; // outside [8,24): must not fault
        (void)c;
        zegarmistrz_unpoison_range((void*)(buf + 8), 16);
        char d = buf[16]; // unpoisoned now
        (void)d;
        write(1, "group-ok\n", 9);
        return 0;
    }
    if (strcmp(which, "fault-load") == 0) {
        zegarmistrz_poison_range((void*)(buf + 8), 16,
                                 ZEGARMISTRZ_POISON_CANNOT_LOAD);
        char c = buf[16]; // inside [8,24): must fault
        (void)c;
        write(1, "NOTREACHED\n", 11);
        return 0;
    }
    if (strcmp(which, "fault-store") == 0) {
        zegarmistrz_poison_range((void*)(buf + 8), 16,
                                 ZEGARMISTRZ_POISON_CANNOT_STORE);
        buf[16] = 'x'; // inside [8,24): must fault
        write(1, "NOTREACHED\n", 11);
        return 0;
    }
    return 2;
}
