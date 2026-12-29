#include "syscall.h"

int pivot_root(const char *new, const char *old)
{
	return zsys_pivot_root(new, old);
}
