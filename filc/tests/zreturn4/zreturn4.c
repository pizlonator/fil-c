#include <stdfil.h>

static __attribute__((noinline)) void foo(void)
{
    int* ptr = zgc_alloc(1);
    zreturn(ptr - 4);
}

int main()
{
    foo();
    return 0;
}

