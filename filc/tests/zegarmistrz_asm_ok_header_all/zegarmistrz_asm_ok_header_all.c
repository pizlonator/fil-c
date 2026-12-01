// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// The whole zegarmistrz.h API surface, used through the header only (the
// existing zegarmistrz_asm_ok mixes in raw asm), with each API called
// more than once and the calls arranged in different orders across two
// passes. Natively every snippet is a no-op (or the self-xor reading 0),
// so canary buffers are unchanged, unpoison-int64 is the identity, and
// the presence probe always reads false.
#include <stdint.h>
#include <stdfil.h>
#include <zegarmistrz.h>

int main(void)
{
    ZASSERT(!is_in_zegarmistrz());

    volatile char buf[32];
    for (unsigned i = 0; i < sizeof(buf); ++i)
        buf[i] = (char)('a' + i);
    volatile char buf2[32];
    for (unsigned i = 0; i < sizeof(buf2); ++i)
        buf2[i] = (char)('A' + i);

    /* First pass: poison, then unpoison-int64 (twice), then unpoison,
       then probe. */
    zegarmistrz_poison_range((const void*)buf, sizeof(buf),
                             ZEGARMISTRZ_POISON_DEFAULT);
    for (unsigned i = 0; i < sizeof(buf); ++i)
        ZASSERT(buf[i] == (char)('a' + i));
    ZASSERT(zegarmistrz_unpoison_int64(0xdeadbeefcafebabeULL) ==
            0xdeadbeefcafebabeULL);
    int canary = 1234;
    uintptr_t pc = (uintptr_t)&canary;
    pc = (uintptr_t)zegarmistrz_unpoison_int64(pc);
    ZASSERT(pc == (uintptr_t)&canary);
    zegarmistrz_unpoison_range((const void*)buf, sizeof(buf));
    for (unsigned i = 0; i < sizeof(buf); ++i)
        ZASSERT(buf[i] == (char)('a' + i));
    ZASSERT(!is_in_zegarmistrz());

    /* Second pass: the same APIs in a different order. */
    zegarmistrz_unpoison_range((const void*)buf2, sizeof(buf2));
    for (unsigned i = 0; i < sizeof(buf2); ++i)
        ZASSERT(buf2[i] == (char)('A' + i));
    zegarmistrz_poison_range((const void*)buf2, sizeof(buf2),
                             ZEGARMISTRZ_POISON_CANNOT_LOAD |
                                 ZEGARMISTRZ_POISON_CANNOT_STORE);
    for (unsigned i = 0; i < sizeof(buf2); ++i)
        ZASSERT(buf2[i] == (char)('A' + i));
    ZASSERT(zegarmistrz_unpoison_int64(42) == 42);
    ZASSERT(zegarmistrz_unpoison_int64(0) == 0);
    ZASSERT(!is_in_zegarmistrz());

    zprintf("zegarmistrz-asm-ok-header-all\n");
    return 0;
}
