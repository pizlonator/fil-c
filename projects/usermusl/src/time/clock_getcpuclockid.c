#include <time.h>
#include <errno.h>
#include <unistd.h>
#include "syscall.h"

int clock_getcpuclockid(pid_t pid, clockid_t *clk)
{
	struct timespec ts;
	clockid_t id = (-pid-1)*8U + 2;
	int saved_errno = errno;
	if (zsys_clock_getres(id, &ts)) {
		int ret = errno;
		errno = saved_errno;
		return ret == EINVAL ? ESRCH : ret;
	}
	*clk = id;
	return 0;
}
