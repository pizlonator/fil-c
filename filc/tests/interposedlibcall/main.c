#include "library.h"
#include <stdfil.h>

/* The library has a function with the same name. Its own calls must arrive here, too. */
int helper(int x)
{
    return x + 100;
}

int main()
{
    ZASSERT(helper(5) == 105);
    ZASSERT(call_helper(5) == 105);
    zprintf("interposed library call ok\n");
    return 0;
}
