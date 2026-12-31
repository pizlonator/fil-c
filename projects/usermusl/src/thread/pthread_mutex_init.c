#include "pthread_impl.h"

int pthread_mutex_init(pthread_mutex_t *restrict m, const pthread_mutexattr_t *restrict a)
{
	/* The robust list is not registered with the kernel, because the kernel
	 * would write through its pointers without any checks. So nobody can
	 * release a mutex if the process that holds it dies. */
	if (a && (a->__attr & 132) == 132) return ENOTSUP;
	*m = (pthread_mutex_t){0};
	if (a) m->_m_type = a->__attr;
	return 0;
}
