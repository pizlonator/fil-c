// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
// Test: is_in_zegarmistrz() via the .zegarmistrz_is_in labeled self-xor.
// Under the emulator the labeled xor produces 1; natively it is a plain
// xor (0) and the section entry is inert. Prints "is-in=<0|1>" and exits 0.
#include <stdio.h>

#include "zegarmistrz.h"

int main(void) {
    printf("is-in=%d\n", (int)is_in_zegarmistrz());
    return 0;
}
