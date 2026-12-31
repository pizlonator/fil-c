#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdfil.h>
#include <unistd.h>

int value(void);

int main()
{
    ZASSERT(value() == 11);
    ZASSERT(getpgrp() == -getpgid(0));
    ZASSERT(dlsym(RTLD_NEXT, "value") == value);
    ZASSERT(dlsym(RTLD_DEFAULT, "value") == value);
    ZASSERT(!dlsym(RTLD_NEXT, "main"));
    zprintf("dlsym next ok\n");
    return 0;
}
