#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdfil.h>
#include <unistd.h>

int value(void)
{
    int (*next)(void) = dlsym(RTLD_NEXT, "value");
    ZASSERT(next);
    ZASSERT(next != value);
    return next() + 1;
}

/* This wraps the function of the libc. */
pid_t getpgrp(void)
{
    pid_t (*next)(void) = dlsym(RTLD_NEXT, "getpgrp");
    ZASSERT(next);
    ZASSERT(next != getpgrp);
    return -next();
}
