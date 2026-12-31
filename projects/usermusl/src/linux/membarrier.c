#include <sys/membarrier.h>
#include "syscall.h"

int __membarrier(int cmd, int flags)
{
	return zsys_membarrier(cmd, flags);
}

weak_alias(__membarrier, membarrier);
