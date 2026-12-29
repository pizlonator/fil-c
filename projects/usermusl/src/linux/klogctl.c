#include <sys/klog.h>
#include "syscall.h"

int klogctl (int type, char *buf, int len)
{
	return zsys_syslog(type, buf, len);
}
