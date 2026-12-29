#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

/* syscall() returns long, so a failed call has to be -1 as a long. */
static void check_error(const char* name, long result, int expected_errno)
{
    if (result != -1 || errno != expected_errno) {
        printf("%s: returned %ld, errno %d\n", name, result, errno);
        exit(1);
    }
}

int main(void)
{
    int fd;

    /* These functions return int in the runtime. */
    check_error("memfd_create", syscall(SYS_memfd_create, "x", ~0u), EINVAL);
    check_error("pidfd_open", syscall(SYS_pidfd_open, -1, 0), EINVAL);
    check_error("renameat2",
                syscall(SYS_renameat2, AT_FDCWD, "filc/test-output/syscallresult/missing",
                        AT_FDCWD, "filc/test-output/syscallresult/other", 0),
                ENOENT);

    /* These ones return long. */
    check_error("copy_file_range", syscall(SYS_copy_file_range, -1, NULL, -1, NULL, 1ul, 0u), EBADF);
    check_error("getrandom", syscall(SYS_getrandom, &fd, sizeof(fd), ~0u), EINVAL);

    /* A result that is not an error stays the same. */
    fd = syscall(SYS_memfd_create, "x", 0);
    if (fd < 0 || syscall(SYS_write, fd, "hello", 5ul) != 5) {
        printf("memfd_create or write failed, errno %d\n", errno);
        return 1;
    }

    printf("syscall results ok\n");
    return 0;
}
