#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdfil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/quota.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__x86_64__)
#include <sys/io.h>
#endif
#if defined(__GLIBC__)
#include <dirent.h>
#include <fts.h>
#include <sys/time.h>
#endif

/* Libc functions that only forward to a syscall. None of them may stop the program. All calls that
   would change the system get arguments that the kernel rejects even for root. */

int capget(void* header, void* data);
int capset(void* header, void* data);
int init_module(void* image, unsigned long size, const char* params);
int delete_module(const char* name, unsigned flags);
int pivot_root(const char* new_root, const char* put_old);

static void fails(const char* name, long result, int errno1, int errno2)
{
    int my_errno = errno;
    zprintf("%s: %ld, %s\n", name, result, strerror(my_errno));
    ZASSERT(result == -1);
    ZASSERT(my_errno == errno1 || my_errno == errno2 || my_errno == EPERM || my_errno == ENOSYS);
}

static void test_files(void)
{
    FILE* file = fopen("/dev/null", "w");
    ZASSERT(file);
    int fd = fileno(file);
    ZASSERT(freopen(NULL, "ae", file) == file);
    ZASSERT(fileno(file) == fd);
    ZASSERT(fcntl(fd, F_GETFL) & O_APPEND);
    ZASSERT(fcntl(fd, F_GETFD) & FD_CLOEXEC);
    ZASSERT(!fclose(file));

    char buf[L_tmpnam];
    ZASSERT(tmpnam(buf) == buf);
    ZASSERT(access(buf, F_OK) == -1);
    char* name = tempnam("/tmp", "filc");
    ZASSERT(name);
    ZASSERT(access(name, F_OK) == -1);
    free(name);

    fails("syncfs", syncfs(-1), EBADF, 0);
    union {
        struct file_handle handle;
        char bytes[sizeof(struct file_handle) + 128];
    } u;
    int mount_id;
    memset(&u, 0, sizeof(u));
    u.handle.handle_bytes = 128;
    fails("name_to_handle_at", name_to_handle_at(-1, "x", &u.handle, &mount_id, 0), EBADF, 0);
    fails("open_by_handle_at", open_by_handle_at(-1, &u.handle, O_RDONLY), EBADF, EINVAL);

    int pipe_fds[2];
    ZASSERT(!pipe(pipe_fds));
    struct iovec iov = { "hello", 5 };
    ZASSERT(vmsplice(pipe_fds[1], &iov, 1, 0) == 5);
    char data[5];
    ZASSERT(read(pipe_fds[0], data, 5) == 5);
    ZASSERT(!memcmp(data, "hello", 5));
    ZASSERT(!close(pipe_fds[0]));
    ZASSERT(!close(pipe_fds[1]));

#if defined(__GLIBC__)
    struct open_how how;
    memset(&how, 0, sizeof(how));
    fails("openat2", openat2(-1, "x", &how, sizeof(how)), EBADF, 0);
#endif
}

static int num_visited;

static int visit(const char* path, const struct stat* st, int type, struct FTW* ftw)
{
    ZASSERT(type == FTW_D || type == FTW_DP || type == FTW_F);
    num_visited++;
    return 0;
}

#if defined(__GLIBC__)
static int is_file(const struct dirent* entry)
{
    return !strcmp(entry->d_name, "file");
}
#endif

static void test_directories(void)
{
    char dir[] = "/tmp/libcwrappersXXXXXX";
    ZASSERT(mkdtemp(dir) == dir);
    char sub[sizeof(dir) + 4];
    snprintf(sub, sizeof(sub), "%s/sub", dir);
    ZASSERT(!mkdir(sub, 0700));
    char file[sizeof(sub) + 5];
    snprintf(file, sizeof(file), "%s/file", sub);
    int fd = open(file, O_CREAT | O_WRONLY, 0600);
    ZASSERT(fd >= 0);
    ZASSERT(!close(fd));

    ZASSERT(!nftw(dir, visit, 10, FTW_PHYS));
    ZASSERT(num_visited == 3);
    ZASSERT(!nftw(dir, visit, 10, FTW_PHYS | FTW_CHDIR | FTW_DEPTH));
    ZASSERT(num_visited == 6);

#if defined(__GLIBC__)
    char* paths[] = { dir, NULL };
    FTS* fts = fts_open(paths, FTS_PHYSICAL, NULL);
    ZASSERT(fts);
    int num_files = 0;
    FTSENT* entry;
    while ((entry = fts_read(fts))) {
        ZASSERT(entry->fts_info == FTS_D || entry->fts_info == FTS_DP || entry->fts_info == FTS_F);
        num_files += entry->fts_info == FTS_F;
    }
    ZASSERT(num_files == 1);
    ZASSERT(!fts_close(fts));

    struct dirent** list;
    ZASSERT(scandirat(AT_FDCWD, sub, &list, is_file, alphasort) == 1);
    ZASSERT(!strcmp(list[0]->d_name, "file"));
    free(list[0]);
    free(list);
#endif

    ZASSERT(!unlink(file));
    ZASSERT(!rmdir(sub));
    ZASSERT(!rmdir(dir));
}

static void test_spawn(void)
{
    /* The child sets its effective IDs to the real ones. */
    posix_spawnattr_t attr;
    ZASSERT(!posix_spawnattr_init(&attr));
    ZASSERT(!posix_spawnattr_setflags(&attr, POSIX_SPAWN_RESETIDS));
    char* argv[] = { "sh", "-c", "exit 7", NULL };
    char* envp[] = { NULL };
    pid_t pid;
    ZASSERT(!posix_spawn(&pid, "/bin/sh", NULL, &attr, argv, envp));
    int status;
    ZASSERT(waitpid(pid, &status, 0) == pid);
    ZASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 7);
    ZASSERT(!posix_spawnattr_destroy(&attr));
}

static void test_memory(void)
{
    size_t size = getpagesize();
    char* page = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ZASSERT(page != MAP_FAILED);
    page[0] = 1;
    unsigned char vec[1] = { 0 };
    ZASSERT(!mincore(page, size, vec));
    ZASSERT(vec[0] & 1);
    fails("remap_file_pages", remap_file_pages(page, size, 0, 0, 0), EINVAL, 0);
}

static void test_time(void)
{
    struct timespec ts = { 1, 0 };
    fails("clock_settime", clock_settime(CLOCK_MONOTONIC, &ts), EINVAL, 0);

    clockid_t clock;
    ZASSERT(!clock_getcpuclockid(getpid(), &clock));
    ZASSERT(!clock_gettime(clock, &ts));
    ZASSERT(clock_getcpuclockid(0x3ffffff, &clock) == ESRCH);
    ZASSERT(!clock_getres(CLOCK_MONOTONIC, NULL));

    ZASSERT(!sched_rr_get_interval(0, &ts));
    fails("sched_rr_get_interval", sched_rr_get_interval(0x3ffffff, &ts), ESRCH, 0);

    int fd = timerfd_create(CLOCK_MONOTONIC, 0);
    ZASSERT(fd >= 0);
    struct itimerspec its = { { 0, 0 }, { 1000, 0 } };
    ZASSERT(!timerfd_settime(fd, 0, &its, NULL));
    memset(&its, 0, sizeof(its));
    ZASSERT(!timerfd_gettime(fd, &its));
    ZASSERT(its.it_value.tv_sec > 0 && its.it_value.tv_sec <= 1000);
    ZASSERT(!close(fd));

#if defined(__GLIBC__)
    struct timezone tz = { 10000, 0 };
    fails("settimeofday(NULL, tz)", settimeofday(NULL, &tz), EINVAL, 0);
#endif
}

static void test_system(void)
{
    char name[100];
    memset(name, 'x', sizeof(name));
    fails("sethostname", sethostname(name, sizeof(name)), EINVAL, 0);
    fails("setdomainname", setdomainname(name, sizeof(name)), EINVAL, 0);
    fails("setns", setns(-1, 0), EBADF, 0);
    fails("acct", acct("/nonexistent/file"), ENOENT, 0);
    /* This turns process accounting off. */
    if (geteuid())
        fails("acct(NULL)", acct(NULL), EPERM, 0);
    fails("pivot_root", pivot_root("/nonexistent/a", "/nonexistent/b"), ENOENT, 0);
    fails("swapon", swapon("/nonexistent/file", 0), ENOENT, 0);
    fails("swapoff", swapoff("/nonexistent/file"), ENOENT, 0);
    fails("klogctl", klogctl(-1, NULL, 0), EINVAL, 0);
    fails("init_module", init_module(name, sizeof(name), ""), ENOEXEC, EINVAL);
    fails("delete_module", delete_module("nonexistent_module", O_NONBLOCK), ENOENT, 0);
    struct dqblk quota;
    fails("quotactl", quotactl(QCMD(Q_GETQUOTA, USRQUOTA), "/nonexistent/device", 0, (void*)&quota),
          ENOENT, 0);
    /* Containers often do not allow this. */
    ZASSERT(!unshare(0) || errno == EPERM);
    ZASSERT(personality(0xffffffff) != -1);

    unsigned header[2] = { 0x20080522, 0 };
    unsigned data[6];
    ZASSERT(!capget(header, data));
    ZASSERT(!capset(header, data));

#if defined(__x86_64__)
    fails("iopl", iopl(4), EINVAL, 0);
    fails("ioperm", ioperm(-1ul, 1, 1), EINVAL, 0);
#endif
}

int main()
{
    test_files();
    test_directories();
    test_spawn();
    test_memory();
    test_time();
    test_system();
    zprintf("libc wrappers ok\n");
    return 0;
}
