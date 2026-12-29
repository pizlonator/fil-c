#include <stdio.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>
#include <string.h>
#include <stdlib.h>
#include "syscall.h"

#define MAXTRIES 100

char *tmpnam(char *buf)
{
	static char internal[L_tmpnam];
	char s[] = "/tmp/tmpnam_XXXXXX";
	int try;
	int r;
	int saved_errno = errno;
	for (try=0; try<MAXTRIES; try++) {
		__randname(s+12);
		r = zsys_readlink(s, (char[1]){0}, 1);
		if (r < 0 && errno == ENOENT) {
			errno = saved_errno;
			return strcpy(buf ? buf : internal, s);
		}
	}
	return 0;
}
