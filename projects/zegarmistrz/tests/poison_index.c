// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
// Test: poison cannot-index, load address, dereference -> guest error.
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include "zegarmistrz.h"

static char target = 'T';

int main(void) {
    static char* volatile ptr = &target;
    zegarmistrz_poison_range((void*)&ptr, sizeof(ptr), 8u); // op=poison, cannot-index
    char* q;
    q = ptr; // volatile load through poisoned memory
    // Dereference through tainted pointer must fault.
    volatile char c = *q;
    (void)c;
    write(1, "NOTREACHED\n", 11);
    return 0;
}
