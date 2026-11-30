// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
// Test: tainted value passed as syscall arg -> guest error + core dump.
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include "zegarmistrz.h"

int main(void) {
    static volatile uint64_t len = 0;
    len = 11;
    zegarmistrz_poison_range((void*)&len, sizeof(len), 8u); // cannot-index
    uint64_t n = len; // volatile load, tainted
    // write(1, msg, tainted_len) must fault on the tainted RDX.
    write(1, "NOTREACHED\n", n);
    return 0;
}
