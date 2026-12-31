#include <sys/swap.h>
#include "syscall.h"

int swapon(const char *path, int flags)
{
	return zsys_swapon(path, flags);
}

int swapoff(const char *path)
{
	return zsys_swapoff(path);
}
