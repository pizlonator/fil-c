#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/membarrier.h>
#include <stdfil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef RWF_APPEND
#define RWF_APPEND 0x10
#endif

#ifndef MLOCK_ONFAULT
#define MLOCK_ONFAULT 1
#endif

static void test_prlimit(void)
{
    struct rlimit before, now, half;
    ZASSERT(!prlimit(0, RLIMIT_NOFILE, NULL, &before));
    ZASSERT(!getrlimit(RLIMIT_NOFILE, &now));
    ZASSERT(before.rlim_cur == now.rlim_cur);
    ZASSERT(before.rlim_max == now.rlim_max);

    half.rlim_cur = before.rlim_cur / 2;
    half.rlim_max = before.rlim_max;
    ZASSERT(!prlimit(getpid(), RLIMIT_NOFILE, &half, &now));
    ZASSERT(now.rlim_cur == before.rlim_cur);
    ZASSERT(!syscall(SYS_prlimit64, 0, RLIMIT_NOFILE, &before, &now));
    ZASSERT(now.rlim_cur == half.rlim_cur);
    ZASSERT(!getrlimit(RLIMIT_NOFILE, &now));
    ZASSERT(now.rlim_cur == before.rlim_cur);

    errno = 0;
    ZASSERT(prlimit(0, 666, NULL, &now) == -1);
    ZASSERT(errno == EINVAL);
}

static void test_files(void)
{
    char name[] = "/tmp/linuxsyscallsXXXXXX";
    int fd = mkstemp(name);
    ZASSERT(fd >= 0);
    ZASSERT(!unlink(name));
    ZASSERT(write(fd, "hello", 5) == 5);

    ZASSERT(!sync_file_range(fd, 0, 0, SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE
                             | SYNC_FILE_RANGE_WAIT_AFTER));
    ZASSERT(!sync_file_range(fd, 1, 4, SYNC_FILE_RANGE_WRITE));
    errno = 0;
    ZASSERT(sync_file_range(fd, -1, 0, SYNC_FILE_RANGE_WRITE) == -1);
    ZASSERT(errno == EINVAL);

    /* Some file systems do not support readahead(). */
    ZASSERT(!readahead(fd, 0, 5) || errno == EINVAL);
    errno = 0;
    ZASSERT(readahead(-1, 0, 5) == -1);
    ZASSERT(errno == EBADF);
    ZASSERT(!close(fd));
}

static void test_vectors(void)
{
    char name[] = "/tmp/linuxsyscallsXXXXXX";
    char start[4] = "", end[8] = "";
    struct iovec out[2] = { { "hel", 3 }, { "lo ", 3 } };
    struct iovec in[2] = { { start, 3 }, { end, 7 } };
    int fd = mkstemp(name);
    ZASSERT(fd >= 0);
    ZASSERT(!unlink(name));
    ZASSERT(syscall(SYS_pwritev2, fd, out, 2, 0L, 0L, 0) == 6);
    out[0].iov_base = "wor";
    out[1].iov_base = "ld";
    out[1].iov_len = 2;
    /* With this flag, the data goes to the end of the file and not to the offset. */
    ZASSERT(syscall(SYS_pwritev2, fd, out, 2, 0L, 0L, RWF_APPEND) == 5);
    ZASSERT(syscall(SYS_preadv2, fd, in, 2, 1L, 0L, 0) == 10);
    ZASSERT(!strcmp(start, "ell"));
    ZASSERT(!strcmp(end, "o world"));

    /* -1 stands for the current position. */
    ZASSERT(lseek(fd, 6, SEEK_SET) == 6);
    ZASSERT(syscall(SYS_preadv2, fd, in, 1, -1L, 0L, 0) == 3);
    ZASSERT(!strcmp(start, "wor"));
    ZASSERT(lseek(fd, 0, SEEK_CUR) == 9);

    errno = 0;
    int result = syscall(SYS_preadv2, fd, in, 2, 0L, 0L, 0x40000000);
    ZASSERT(result == -1);
    ZASSERT(errno == EOPNOTSUPP);
#ifdef __GLIBC__
    ZASSERT(pwritev2(fd, out, 1, 0, RWF_APPEND) == 3);
    ZASSERT(preadv2(fd, in, 2, 6, 0) == 8);
    ZASSERT(!strcmp(start, "wor"));
    ZASSERT(!memcmp(end, "ldwor", 5));
    errno = 0;
    ZASSERT(preadv2(fd, in, 2, 0, 0x40000000) == -1);
    ZASSERT(errno == EOPNOTSUPP);
#endif
    ZASSERT(!close(fd));
}

static void test_memory(void)
{
    size_t page = sysconf(_SC_PAGESIZE);
    char* memory = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ZASSERT(memory != MAP_FAILED);
    /* The limit for locked memory can be too low. */
    if (mlock2(memory, page, MLOCK_ONFAULT))
        ZASSERT(errno == ENOMEM || errno == EPERM);
    else
        ZASSERT(!munlock(memory, page));
    errno = 0;
    ZASSERT(mlock2(memory, page, 666) == -1);
    ZASSERT(errno == EINVAL);
    ZASSERT(!munmap(memory, page));

    /* Same as for mlock(): memory that does not come from mmap() can not be locked. */
    char* heap = malloc(16);
    errno = 0;
    ZASSERT(mlock2(heap, 16, MLOCK_ONFAULT) == -1);
    ZASSERT(errno == ENOMEM);
    free(heap);
}

static void test_membarrier(void)
{
    int commands = syscall(SYS_membarrier, MEMBARRIER_CMD_QUERY, 0);
    if (commands == -1) {
        ZASSERT(errno == ENOSYS || errno == EPERM);
        return;
    }
    if (commands & MEMBARRIER_CMD_PRIVATE_EXPEDITED) {
        ZASSERT(!syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0));
        ZASSERT(!syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0));
    }
    errno = 0;
    commands = syscall(SYS_membarrier, -1, 0);
    ZASSERT(commands == -1);
    ZASSERT(errno == EINVAL);
}

static void run_child(const char* name, int fd)
{
    char* argv[] = { "linuxsyscalls", (char*)name, NULL };
    char* envp[] = { "LINUXSYSCALLS=child", NULL };
    fflush(stdout);
    int pid = fork();
    ZASSERT(pid >= 0);
    if (!pid) {
        if (!strcmp(name, "fexecve"))
            fexecve(fd, argv, envp);
        else
            syscall(SYS_execveat, fd, "", argv, envp, AT_EMPTY_PATH);
        zprintf("%s failed: %s\n", name, strerror(errno));
        _exit(1);
    }
    int status;
    ZASSERT(waitpid(pid, &status, 0) == pid);
    ZASSERT(WIFEXITED(status));
    ZASSERT(!WEXITSTATUS(status));
}

static void test_exec(void)
{
    int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    ZASSERT(fd >= 0);
    run_child("fexecve", fd);
    run_child("execveat", fd);
    ZASSERT(!close(fd));

    char* argv[] = { "linuxsyscalls", NULL };
    errno = 0;
    int result = syscall(SYS_execveat, AT_FDCWD, "/tmp/linuxsyscalls-missing", argv, NULL, 0);
    ZASSERT(result == -1);
    ZASSERT(errno == ENOENT);
}

int main(int argc, char** argv)
{
    if (argc == 2) {
        char* value = getenv("LINUXSYSCALLS");
        ZASSERT(value);
        ZASSERT(!strcmp(value, "child"));
        printf("%s ok\n", argv[1]);
        return 0;
    }
    test_prlimit();
    test_files();
    test_vectors();
    test_memory();
    test_membarrier();
    test_exec();
    printf("linux syscalls ok\n");
    return 0;
}
