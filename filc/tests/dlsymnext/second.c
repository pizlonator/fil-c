#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdfil.h>

int value(void)
{
    /* No library after this one has it. */
    ZASSERT(!dlsym(RTLD_NEXT, "value"));
    ZASSERT(dlerror());
    return 10;
}
