#define _GNU_SOURCE
#include <aio.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdfil.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef SI_ASYNCNL
#define SI_ASYNCNL (-60)
#endif

/* Every test uses its own value, so a signal of an earlier test cannot be mistaken for the right one. */
static void wait_for_signal(int signo, int code, int value)
{
    sigset_t set;
    siginfo_t info;
    struct timespec timeout = { 30, 0 };
    sigemptyset(&set);
    sigaddset(&set, signo);
    memset(&info, 0, sizeof(info));
    ZASSERT(sigtimedwait(&set, &info, &timeout) == signo);
    ZASSERT(info.si_signo == signo);
    ZASSERT(info.si_code == code);
    ZASSERT(info.si_pid == getpid());
    ZASSERT(info.si_uid == getuid());
    ZASSERT(info.si_value.sival_int == value);
}

static void init(struct aiocb* cb, int fd, char* buf, size_t size, off_t offset)
{
    memset(cb, 0, sizeof(*cb));
    cb->aio_fildes = fd;
    cb->aio_buf = buf;
    cb->aio_nbytes = size;
    cb->aio_offset = offset;
    cb->aio_sigevent.sigev_notify = SIGEV_NONE;
}

static void wait_for(struct aiocb* cb)
{
    const struct aiocb* list[1] = { cb };
    while (aio_error(cb) == EINPROGRESS)
        ZASSERT(!aio_suspend(list, 1, NULL) || errno == EINTR);
}

struct notification {
    sem_t sem;
    int number;
};

static void notify(union sigval value)
{
    struct notification* notification = value.sival_ptr;
    notification->number++;
    ZASSERT(!sem_post(&notification->sem));
}

static void test_transfer(int fd)
{
    char out[] = "hello from aio";
    char in[sizeof(out)];
    struct aiocb cb;

    init(&cb, fd, out, sizeof(out), 0);
    ZASSERT(!aio_write(&cb));
    wait_for(&cb);
    ZASSERT(!aio_error(&cb));
    ZASSERT(aio_return(&cb) == sizeof(out));

    init(&cb, fd, NULL, 0, 0);
    ZASSERT(!aio_fsync(O_SYNC, &cb));
    wait_for(&cb);
    ZASSERT(!aio_error(&cb));
    ZASSERT(!aio_return(&cb));

    memset(in, 0, sizeof(in));
    init(&cb, fd, in, sizeof(in), 0);
    ZASSERT(!aio_read(&cb));
    wait_for(&cb);
    ZASSERT(!aio_error(&cb));
    ZASSERT(aio_return(&cb) == sizeof(in));
    ZASSERT(!memcmp(in, out, sizeof(in)));
}

static void test_signal(int fd)
{
    char in[5];
    struct aiocb cb;

    memset(in, 0, sizeof(in));
    init(&cb, fd, in, sizeof(in), 0);
    cb.aio_sigevent.sigev_notify = SIGEV_SIGNAL;
    cb.aio_sigevent.sigev_signo = SIGUSR1;
    cb.aio_sigevent.sigev_value.sival_int = 101;
    ZASSERT(!aio_read(&cb));
    wait_for_signal(SIGUSR1, SI_ASYNCIO, 101);
    ZASSERT(!aio_error(&cb));
    ZASSERT(aio_return(&cb) == sizeof(in));
    ZASSERT(!memcmp(in, "hello", sizeof(in)));
}

static void test_thread(int fd)
{
    char in[5];
    struct aiocb cb;
    struct notification* notification = calloc(1, sizeof(struct notification));

    ZASSERT(!sem_init(&notification->sem, 0, 0));
    memset(in, 0, sizeof(in));
    init(&cb, fd, in, sizeof(in), 0);
    cb.aio_sigevent.sigev_notify = SIGEV_THREAD;
    cb.aio_sigevent.sigev_notify_function = notify;
    cb.aio_sigevent.sigev_value.sival_ptr = notification;
    ZASSERT(!aio_read(&cb));
    while (sem_wait(&notification->sem))
        ZASSERT(errno == EINTR);
    ZASSERT(notification->number == 1);
    ZASSERT(!aio_error(&cb));
    ZASSERT(aio_return(&cb) == sizeof(in));
    ZASSERT(!memcmp(in, "hello", sizeof(in)));
}

static void test_list(int fd)
{
    char in[2][5];
    struct aiocb cbs[2];
    struct aiocb* list[2] = { cbs, cbs + 1 };
    struct sigevent event;

    memset(in, 0, sizeof(in));
    init(cbs, fd, in[0], 5, 0);
    init(cbs + 1, fd, in[1], 4, 6);
    cbs[0].aio_lio_opcode = LIO_READ;
    cbs[1].aio_lio_opcode = LIO_READ;
    ZASSERT(!lio_listio(LIO_WAIT, list, 2, NULL));
    ZASSERT(!aio_error(cbs));
    ZASSERT(!aio_error(cbs + 1));
    ZASSERT(aio_return(cbs) == 5);
    ZASSERT(aio_return(cbs + 1) == 4);
    ZASSERT(!memcmp(in[0], "hello", 5));
    ZASSERT(!memcmp(in[1], "from", 4));

    memset(in, 0, sizeof(in));
    memset(&event, 0, sizeof(event));
    event.sigev_notify = SIGEV_SIGNAL;
    event.sigev_signo = SIGUSR1;
    event.sigev_value.sival_int = 102;
    ZASSERT(!lio_listio(LIO_NOWAIT, list, 2, &event));
    wait_for_signal(SIGUSR1, SI_ASYNCIO, 102);
    ZASSERT(!aio_error(cbs));
    ZASSERT(!aio_error(cbs + 1));
    ZASSERT(aio_return(cbs) == 5);
    ZASSERT(aio_return(cbs + 1) == 4);
    ZASSERT(!memcmp(in[0], "hello", 5));
    ZASSERT(!memcmp(in[1], "from", 4));
}

static void test_syscall(void)
{
    siginfo_t info;

    memset(&info, 0, sizeof(info));
    /* The kernel ignores this number and uses the one from the argument. */
    info.si_signo = SIGUSR2;
    info.si_code = SI_QUEUE;
    info.si_pid = getpid();
    info.si_uid = getuid();
    info.si_value.sival_int = 103;
    ZASSERT(!syscall(SYS_rt_sigqueueinfo, getpid(), SIGUSR1, &info));
    wait_for_signal(SIGUSR1, SI_QUEUE, 103);

    info.si_value.sival_int = 104;
    ZASSERT(!syscall(SYS_rt_tgsigqueueinfo, getpid(), (int)syscall(SYS_gettid), SIGUSR1, &info));
    wait_for_signal(SIGUSR1, SI_QUEUE, 104);

    /* No thread has this number. */
    errno = 0;
    ZASSERT((int)syscall(SYS_rt_tgsigqueueinfo, getpid(), 0x7fffffff, SIGUSR1, &info) == -1);
    ZASSERT(errno == ESRCH);
}

#ifdef __GLIBC__
static void* wait_in_thread(void* arg)
{
    wait_for_signal(SIGUSR2, SI_QUEUE, 105);
    return arg;
}

static void test_glibc(void)
{
    pthread_t thread;
    union sigval value;
    void* result;
    struct gaicb request;
    struct gaicb* list[1] = { &request };
    struct addrinfo hints;
    struct sigevent event;

    memset(&value, 0, sizeof(value));
    value.sival_int = 105;
    ZASSERT(!pthread_create(&thread, NULL, wait_in_thread, &thread));
    ZASSERT(!pthread_sigqueue(thread, SIGUSR2, value));
    ZASSERT(!pthread_join(thread, &result));
    ZASSERT(result == &thread);
    ZASSERT(pthread_sigqueue(pthread_self(), 1000, value) == EINVAL);

    memset(&hints, 0, sizeof(hints));
    hints.ai_flags = AI_NUMERICHOST;
    hints.ai_family = AF_INET;
    memset(&request, 0, sizeof(request));
    request.ar_name = "127.0.0.1";
    request.ar_request = &hints;
    memset(&event, 0, sizeof(event));
    event.sigev_notify = SIGEV_SIGNAL;
    event.sigev_signo = SIGUSR1;
    event.sigev_value.sival_int = 106;
    ZASSERT(!getaddrinfo_a(GAI_NOWAIT, list, 1, &event));
    wait_for_signal(SIGUSR1, SI_ASYNCNL, 106);
    ZASSERT(!gai_error(&request));
    ZASSERT(((struct sockaddr_in*)request.ar_result->ai_addr)->sin_addr.s_addr
            == htonl(INADDR_LOOPBACK));
    freeaddrinfo(request.ar_result);
}
#endif

int main()
{
    char name[] = "/tmp/posixaio-XXXXXX";
    sigset_t set;
    int fd = mkstemp(name);

    ZASSERT(fd >= 0);
    ZASSERT(!unlink(name));
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGUSR2);
    ZASSERT(!pthread_sigmask(SIG_BLOCK, &set, NULL));

    test_transfer(fd);
    test_signal(fd);
    test_thread(fd);
    test_list(fd);
    test_syscall();
#ifdef __GLIBC__
    test_glibc();
#endif
    ZASSERT(!close(fd));
    return 0;
}
