#include <regex.h>
#include <stdfil.h>
#include <stdio.h>
#include <string.h>

/* The number of transitions grows with letters * letters * repeats. */
static int compile_repeated_set(int letters, int repeats)
{
    char pattern[4096];
    regex_t regex;
    char* end = pattern;

    *end++ = '[';
    memset(end, 'a', letters);
    end += letters;
    *end++ = ']';
    memset(end, '+', repeats);
    end[repeats] = 0;

    int result = regcomp(&regex, pattern, REG_EXTENDED);
    if (!result) {
        ZASSERT(!regexec(&regex, "aaa", 0, NULL, 0));
        ZASSERT(regexec(&regex, "bbb", 0, NULL, 0) == REG_NOMATCH);
        regfree(&regex);
    }
    return result;
}

int main(void)
{
    ZASSERT(!compile_repeated_set(16, 4));

#ifndef __GLIBC__
    /* This needs more than 2^32 transitions. An error is fine, but regcomp() must not
       use a number that has wrapped around. In glibc, every '+' doubles the size of the
       expression, so this would use all memory there. */
    int result = compile_repeated_set(2048, 1024);
    ZASSERT(!result || result == REG_ESPACE);
#endif

    printf("regcomp ok\n");
    return 0;
}
