// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
// Test: poison cannot-load, then load -> guest error + core dump.
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include "zegarmistrz.h"

static volatile char buf[64];

int main(void) {
    buf[0] = 'x';
    zegarmistrz_poison_range((void*)buf, sizeof(buf), 1u); // op=poison, cannot-load
    // This load must fault.
    char c = buf[0];
    (void)c;
    write(1, "NOTREACHED\n", 11);
    return 0;
}
