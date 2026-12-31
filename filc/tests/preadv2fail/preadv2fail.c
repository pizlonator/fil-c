#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

int main()
{
    struct iovec vector;
    int fd = open("/dev/zero", O_RDONLY);
    vector.iov_base = malloc(64);
    vector.iov_len = 65;
    syscall(SYS_preadv2, fd, &vector, 1, 0L, 0L, 0);
    printf("Should not get here.\n");
    return 0;
}
