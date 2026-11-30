// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
// Test: the unpoison-less twin of unpoison_int64.c -- the same poison +
// sum, but no zegarmistrz_unpoison_int64() call before the branch: under
// the emulator the branch faults (tainted cannot-branch value -> exit 139 +
// core). Natively the poison is a no-op, so this passes (exit 0): the
// guest proves the unpoison-int64 in unpoison_int64.c is what makes that
// one work, i.e. the mechanism is real and not vacuous.
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#include "zegarmistrz.h"

static volatile char buf[64];

static unsigned long long checksum(void) {
    unsigned long long sum = 0;
    for (int i = 0; i < (int)sizeof(buf); i++)
        sum = sum * 31u + (unsigned char)buf[i];
    return sum;
}

int main(void) {
    buf[0] = 'd';
    zegarmistrz_poison_range((void*)buf, sizeof(buf),
                             ZEGARMISTRZ_POISON_DEFAULT);
    unsigned long long sum = checksum();
    // NO unpoison-int64 here: branching on the checksum must fault.
    if (sum == 0)
        return 1;
    write(1, "NOTREACHED\n", 11);
    return 0;
}
