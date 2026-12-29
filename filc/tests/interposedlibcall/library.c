#include "library.h"

__attribute__((noinline)) int helper(int x)
{
    return x + 1;
}

int call_helper(int x)
{
    return helper(x);
}
