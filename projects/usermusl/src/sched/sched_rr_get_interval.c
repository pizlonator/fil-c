#include <sched.h>
#include "syscall.h"

int sched_rr_get_interval(pid_t pid, struct timespec *ts)
{
	return zsys_sched_rr_get_interval(pid, ts);
}
