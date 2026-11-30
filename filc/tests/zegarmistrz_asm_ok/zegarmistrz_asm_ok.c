// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// The zegarmistrz section-label snippets (see
// projects/zegarmistrz/include/zegarmistrz.h) run natively under Fil-C:
// FilPizlonator's inline-assembly checker allowlists the labeled-snippet
// pattern, so the self-moves and the self-xor execute verbatim. Natively
// they are no-ops (and the presence probe reads 0), so this test asserts
// that: no crash, a poisoned/unpoisoned canary buffer is unchanged, and
// unpoison-int64 is the identity.
#include <stdint.h>
#include <stdfil.h>
#include <zegarmistrz.h>

int main(void)
{
    /* Native execution: the .zegarmistrz_is_in labeled self-xor reads 0.
       (Under the zegarmistrz emulator the same xor reads 1 -- that flow is
       covered by projects/zegarmistrz's zegfilc-emulated case.) */
    ZASSERT(!is_in_zegarmistrz());

    /* Poison + unpoison round trip: natively both are no-ops, so a canary
       value written before the calls must be unchanged after them. */
    volatile char buf[32];
    for (unsigned i = 0; i < sizeof(buf); ++i)
        buf[i] = (char)('a' + i);
    zegarmistrz_poison_range((const void*)buf, sizeof(buf),
                             ZEGARMISTRZ_POISON_DEFAULT);
    for (unsigned i = 0; i < sizeof(buf); ++i)
        ZASSERT(buf[i] == (char)('a' + i));
    zegarmistrz_unpoison_range((const void*)buf, sizeof(buf));
    for (unsigned i = 0; i < sizeof(buf); ++i)
        ZASSERT(buf[i] == (char)('a' + i));

    /* Unpoison-int64 is the identity on integers... */
    ZASSERT(zegarmistrz_unpoison_int64(42) == 42);
    /* ...and round-trips a pointer-as-integer value exactly.  The pointer
       is cast to an integer before the asm (what the checker wants), and
       the integer round-trips: the value must come back bit-for-bit.  (The
       int* itself cannot be rebuilt by casting back -- under Fil-C that
       would drop the capability -- so only the integer is checked.) */
    int canary = 1234;
    uintptr_t pc = (uintptr_t)&canary;
    pc = (uintptr_t)zegarmistrz_unpoison_int64(pc);
    ZASSERT(pc == (uintptr_t)&canary);

    zprintf("zegarmistrz-asm-ok\n");
    return 0;
}
