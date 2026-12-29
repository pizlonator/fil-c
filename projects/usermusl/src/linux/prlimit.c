#define _GNU_SOURCE
#include <sys/resource.h>
#include "syscall.h"

int prlimit(pid_t pid, int resource, const struct rlimit *new_limit, struct rlimit *old_limit)
{
	return zsys_prlimit(pid, resource, new_limit, old_limit);
}
