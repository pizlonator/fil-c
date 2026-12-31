#include "syscall.h"

int capset(void *a, void *b)
{
	return zsys_capset(a, b);
}

int capget(void *a, void *b)
{
	return zsys_capget(a, b);
}
