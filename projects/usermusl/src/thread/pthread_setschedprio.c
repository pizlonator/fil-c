#include "pthread_impl.h"
#include "lock.h"

int pthread_setschedprio(pthread_t t, int prio)
{
	int r = 0;
	sigset_t set;
	struct sched_param param = { .sched_priority = prio };
	__block_app_sigs(&set);
	LOCK(t->killlock);
	if (!t->tid) {
		r = ESRCH;
	} else {
		int saved_errno = errno;
		if (zsys_sched_setparam(t->tid, &param)) r = errno;
		errno = saved_errno;
	}
	UNLOCK(t->killlock);
	__restore_sigs(&set);
	return r;
}
