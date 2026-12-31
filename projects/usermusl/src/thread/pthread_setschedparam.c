#include "pthread_impl.h"
#include "lock.h"

int pthread_setschedparam(pthread_t t, int policy, const struct sched_param *param)
{
	int r;
	sigset_t set;
	__block_app_sigs(&set);
	LOCK(t->killlock);
	if (!t->tid) {
		r = ESRCH;
	} else {
		int saved_errno = errno;
		r = zsys_sched_setscheduler(t->tid, policy, param) ? errno : 0;
		errno = saved_errno;
	}
	UNLOCK(t->killlock);
	__restore_sigs(&set);
	return r;
}
