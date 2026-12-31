#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdfil.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

static void check_times(int fd, time_t access_time, time_t modification_time)
{
    struct stat st;
    ZASSERT(!fstat(fd, &st));
    ZASSERT(st.st_atim.tv_sec == access_time);
    ZASSERT(st.st_mtim.tv_sec == modification_time);
}

int main()
{
    char name[] = "/tmp/filc-nullpaths-XXXXXX";
    int fd = mkstemp(name);
    ZASSERT(fd >= 0);
    ZASSERT(!unlink(name));

    /* If the path is NULL, Linux changes the file that the descriptor refers to. */
    struct timespec times[2] = { { 1000, 0 }, { 2000, 0 } };
    ZASSERT(!utimensat(fd, NULL, times, 0));
    check_times(fd, 1000, 2000);

    struct timeval timevals[2] = { { 3000, 0 }, { 4000, 0 } };
    ZASSERT(!futimesat(fd, NULL, timevals));
    check_times(fd, 3000, 4000);

    ZASSERT(utimensat(-1, NULL, times, 0) == -1);
    ZASSERT(errno == EBADF);

    ZASSERT(!close(fd));
    zprintf("null paths ok\n");
    return 0;
}
