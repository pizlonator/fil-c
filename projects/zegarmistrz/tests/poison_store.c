// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
// Test: poison cannot-store, then store -> guest error + core dump.
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include "zegarmistrz.h"

static volatile char buf[64];

int main(void) {
    zegarmistrz_poison_range((void*)buf, sizeof(buf), 2u); // op=poison, cannot-store
    // This store must fault.
    buf[0] = 'y';
    write(1, "NOTREACHED\n", 11);
    return 0;
}
