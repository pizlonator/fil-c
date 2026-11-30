// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
// Test: poison then unpoison -> access succeeds, exit 0.
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include "zegarmistrz.h"

static volatile char buf[64];

int main(void) {
    buf[0] = 'q';
    zegarmistrz_poison_range((void*)buf, sizeof(buf), 1u | 2u | 4u | 8u);
    zegarmistrz_unpoison_range((void*)buf, sizeof(buf)); // unpoison
    if (buf[0] != 'q')
        return 1;
    buf[1] = 'w';
    if (buf[1] != 'w')
        return 2;
    write(1, "unpoison-ok\n", 12);
    return 0;
}
