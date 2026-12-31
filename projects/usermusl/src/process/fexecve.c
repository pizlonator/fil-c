#define _GNU_SOURCE
#include <unistd.h>
#include "syscall.h"

int fexecve(int fd, char *const argv[], char *const envp[])
{
	return zsys_fexecve(fd, argv, envp);
}
