// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// Fil-C guest for the zegarmistrz section-label host calls: this guest is
// compiled with the repo-root Fil-C clang (see the zegfilc-emulated case in
// run-tests), so the labeled snippets in <zegarmistrz.h> are allowlisted by
// FilPizlonator's inline-assembly checker and execute verbatim in the
// pizlonated binary. Under the emulator the labeled self-xor makes
// is_in_zegarmistrz() read 1, the poisoned buffer taints the checksum
// computed from it, and the unpoison-int64 clears the taint so that
// branching on the checksum is legal again.
#include <stdint.h>
#include <stdio.h>

#include <zegarmistrz.h>

static volatile char buf[64];

static unsigned long long checksum(void) {
    unsigned long long sum = 0;
    for (int i = 0; i < (int)sizeof(buf); i++)
        sum = sum * 31u + (unsigned char)buf[i];
    return sum;
}

int main(void) {
    printf("is-in=%d\n", (int)is_in_zegarmistrz());
    buf[0] = 'z';
    zegarmistrz_poison_range((const void*)buf, sizeof(buf),
                             ZEGARMISTRZ_POISON_DEFAULT);
    unsigned long long sum = checksum();
    sum = zegarmistrz_unpoison_int64(sum);
    /* Branch on the unpoisoned checksum: legal only because the
       unpoison-int64 cleared the register's taint. */
    if (sum == 0)
        return 1;
    zegarmistrz_unpoison_range((const void*)buf, sizeof(buf));
    buf[1] = 'f';
    printf("zegfilc-ok\n");
    return 0;
}
