#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expression, expected) do { \
    int result_ = (expression); \
    if (result_ != (expected)) { \
        printf("line %d: %s returned %d instead of %d\n", __LINE__, #expression, result_, (expected)); \
        exit(1); \
    } \
} while (0)

#define COUNT 10000

struct shared {
    pthread_mutex_t lock;
    unsigned count;
};

static pthread_barrier_t barrier;

static void* lock_and_exit(void* arg)
{
    CHECK(pthread_mutex_lock(arg), 0);
    pthread_barrier_wait(&barrier);
    /* Give the main thread time to wait for the mutex. The result is the same if it does not. */
    usleep(50000);
    return NULL;
}

static void* lock_only(void* arg)
{
    CHECK(pthread_mutex_lock(arg), 0);
    return NULL;
}

static void let_owner_exit(pthread_mutex_t* mutex, int recover)
{
    pthread_t thread;

    CHECK(pthread_create(&thread, NULL, lock_and_exit, mutex), 0);
    pthread_barrier_wait(&barrier);
    CHECK(pthread_mutex_lock(mutex), EOWNERDEAD);
    if (recover)
        CHECK(pthread_mutex_consistent(mutex), 0);
    CHECK(pthread_mutex_unlock(mutex), 0);
    CHECK(pthread_join(thread, NULL), 0);
}

static void test_robust(int type, int protocol)
{
    pthread_mutexattr_t attr;
    pthread_mutex_t mutex;
    pthread_t thread;
    int robust = -1;

    CHECK(pthread_mutexattr_init(&attr), 0);
    CHECK(pthread_mutexattr_settype(&attr, type), 0);
    CHECK(pthread_mutexattr_setprotocol(&attr, protocol), 0);
    CHECK(pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST), 0);
    CHECK(pthread_mutexattr_getrobust(&attr, &robust), 0);
    CHECK(robust, PTHREAD_MUTEX_ROBUST);
    CHECK(pthread_mutex_init(&mutex, &attr), 0);

    let_owner_exit(&mutex, 1);
    CHECK(pthread_mutex_lock(&mutex), 0);
    CHECK(pthread_mutex_unlock(&mutex), 0);

    /* Nobody waits when the owner exits. */
    CHECK(pthread_create(&thread, NULL, lock_only, &mutex), 0);
    CHECK(pthread_join(thread, NULL), 0);
    CHECK(pthread_mutex_trylock(&mutex), EOWNERDEAD);
    CHECK(pthread_mutex_consistent(&mutex), 0);
    CHECK(pthread_mutex_unlock(&mutex), 0);
    CHECK(pthread_create(&thread, NULL, lock_only, &mutex), 0);
    CHECK(pthread_join(thread, NULL), 0);
    CHECK(pthread_mutex_lock(&mutex), EOWNERDEAD);
    CHECK(pthread_mutex_consistent(&mutex), 0);
    CHECK(pthread_mutex_unlock(&mutex), 0);

    let_owner_exit(&mutex, 0);
    CHECK(pthread_mutex_lock(&mutex), ENOTRECOVERABLE);
    CHECK(pthread_mutex_destroy(&mutex), 0);
}

static void count_up(struct shared* shared, int type)
{
    unsigned i;

    for (i = 0; i < COUNT; ++i) {
        CHECK(pthread_mutex_lock(&shared->lock), 0);
        if (type == PTHREAD_MUTEX_RECURSIVE) {
            CHECK(pthread_mutex_lock(&shared->lock), 0);
            CHECK(pthread_mutex_unlock(&shared->lock), 0);
        } else
            CHECK(pthread_mutex_lock(&shared->lock), EDEADLK);
        shared->count++;
        CHECK(pthread_mutex_unlock(&shared->lock), 0);
    }
}

static void test_shared(int type)
{
    pthread_mutexattr_t attr;
    struct shared* shared;
    int status;
    pid_t child;

    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(shared == MAP_FAILED, 0);
    CHECK(pthread_mutexattr_init(&attr), 0);
    CHECK(pthread_mutexattr_settype(&attr, type), 0);
    CHECK(pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED), 0);
    CHECK(pthread_mutex_init(&shared->lock, &attr), 0);

    child = fork();
    CHECK(child < 0, 0);
    count_up(shared, type);
    if (!child)
        _exit(0);
    CHECK(waitpid(child, &status, 0), child);
    CHECK(status, 0);
    CHECK(shared->count, 2 * COUNT);

    /* If the owner is another process, nobody can report that it died. */
    CHECK(pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST), 0);
    CHECK(pthread_mutex_init(&shared->lock, &attr), ENOTSUP);
}

int main(void)
{
    CHECK(pthread_barrier_init(&barrier, NULL, 2), 0);
    test_robust(PTHREAD_MUTEX_NORMAL, PTHREAD_PRIO_NONE);
    test_robust(PTHREAD_MUTEX_RECURSIVE, PTHREAD_PRIO_NONE);
    test_robust(PTHREAD_MUTEX_ERRORCHECK, PTHREAD_PRIO_NONE);
    test_robust(PTHREAD_MUTEX_NORMAL, PTHREAD_PRIO_INHERIT);
    test_robust(PTHREAD_MUTEX_RECURSIVE, PTHREAD_PRIO_INHERIT);
    test_robust(PTHREAD_MUTEX_ERRORCHECK, PTHREAD_PRIO_INHERIT);
    test_shared(PTHREAD_MUTEX_RECURSIVE);
    test_shared(PTHREAD_MUTEX_ERRORCHECK);
    printf("robust mutexes ok\n");
    return 0;
}
