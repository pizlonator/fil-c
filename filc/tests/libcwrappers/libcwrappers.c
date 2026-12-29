#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdfil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/quota.h>
#include <sys/swap.h>
#include <time.h>
#include <unistd.h>
#if defined(__x86_64__)
#include <sys/io.h>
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

    ZASSERT(!sched_rr_get_interval(0, &ts));
    fails("sched_rr_get_interval", sched_rr_get_interval(0x3ffffff, &ts), ESRCH, 0);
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
    test_memory();
    test_time();
    test_system();
    zprintf("libc wrappers ok\n");
    return 0;
}
