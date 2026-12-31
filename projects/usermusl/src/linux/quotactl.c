#include <sys/quota.h>
#include "syscall.h"

int quotactl(int cmd, const char *special, int id, char *addr)
{
	return zsys_quotactl(cmd, special, id, addr);
}
