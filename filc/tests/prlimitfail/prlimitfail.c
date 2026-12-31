#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>

int main()
{
    rlim_t* values = malloc(sizeof(struct rlimit));
    /* There is only room for half of a struct rlimit. */
    prlimit(0, RLIMIT_NOFILE, NULL, (struct rlimit*)(values + 1));
    printf("Should not get here.\n");
    return 0;
}
