// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
// Test: zegarmistrz_unpoison_int64() -- the one-GPR unpoison-int64 host
// call (the .zegarmistrz_unpoison_int64 labeled self-move). A buffer is
// poisoned with CANNOT_BRANCH|CANNOT_INDEX (ZEGARMISTRZ_POISON_DEFAULT), a
// checksum is computed over it, the checksum is unpoisoned, and the
// checksum is then BRANCHED on: without the unpoison the branch faults (see
// unpoison_int64_missing.c), with it the branch is legal. Also unpoisons a
// pointer-as-integer and reads through the unpoisoned pointer -- the
// register taint is what is cleared, so a pointer value unpoisoned in
// place works exactly like an unpoisoned integer. Prints "unpoison-int64-ok"
// and exits 0; natively the whole thing is a no-op chain and also exits 0.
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
    sum = zegarmistrz_unpoison_int64(sum);
    // Branch on the unpoisoned checksum: legal only because the
    // unpoison-int64 cleared the register's taint.
    if (sum == 0)
        return 1;
    // Unpoison a pointer value (passed as an integer) and use it.
    volatile char* p = (volatile char*)(uintptr_t)zegarmistrz_unpoison_int64(
        (uintptr_t)(buf + 1));
    *p = 'e'; // index through the unpoisoned pointer: legal now
    write(1, "unpoison-int64-ok\n", 18);
    return 0;
}
