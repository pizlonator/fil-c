#include <dlfcn.h>
#include "dynlink.h"
#include <pizlonated_syscalls.h>

void *dlsym(void *restrict p, const char *restrict s)
{
    if (p == RTLD_NEXT)
        return zsys_dlsym_next(s, __builtin_return_address(0));
    return zsys_dlsym(p, s);
}
