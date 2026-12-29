#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdfil.h>
#include <stdlib.h>

static void check(int expected_policy, int expected_priority)
{
    int policy = -1;
    struct sched_param param = { .sched_priority = -1 };
    ZASSERT(!pthread_getschedparam(pthread_self(), &policy, &param));
    ZASSERT(policy == expected_policy);
    ZASSERT(param.sched_priority == expected_priority);
}

static void* thread_main(void* arg)
{
    int* expected = arg;
    check(expected[0], expected[1]);
    return arg;
}

static int create(int policy, int priority)
{
    pthread_attr_t attr;
    pthread_t thread;
    struct sched_param param = { .sched_priority = priority };
    int expected[] = { policy, priority };
    void* result = NULL;
    ZASSERT(!pthread_attr_init(&attr));
    ZASSERT(!pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED));
    ZASSERT(!pthread_attr_setschedpolicy(&attr, policy));
    ZASSERT(!pthread_attr_setschedparam(&attr, &param));
    int error = pthread_create(&thread, &attr, thread_main, expected);
    if (!error) {
        ZASSERT(!pthread_join(thread, &result));
        ZASSERT(result == expected);
    }
    ZASSERT(!pthread_attr_destroy(&attr));
    return error;
}

#ifdef __GLIBC__
/* musl cannot set the affinity of a new thread. */
static void* affinity_main(void* arg)
{
    cpu_set_t set;
    ZASSERT(!pthread_getaffinity_np(pthread_self(), sizeof(set), &set));
    ZASSERT(CPU_EQUAL(&set, (cpu_set_t*)arg));
    return arg;
}

static void test_affinity(void)
{
    cpu_set_t set;
    pthread_attr_t attr;
    pthread_t thread;
    void* result = NULL;
    int cpu;

    ZASSERT(!sched_getaffinity(0, sizeof(set), &set));
    for (cpu = 0; !CPU_ISSET(cpu, &set); ++cpu);
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    ZASSERT(!pthread_attr_init(&attr));
    ZASSERT(!pthread_attr_setaffinity_np(&attr, sizeof(set), &set));
    ZASSERT(!pthread_create(&thread, &attr, affinity_main, &set));
    ZASSERT(!pthread_join(thread, &result));
    ZASSERT(result == &set);

    /* No CPU at all. */
    CPU_ZERO(&set);
    ZASSERT(!pthread_attr_setaffinity_np(&attr, sizeof(set), &set));
    ZASSERT(pthread_create(&thread, &attr, affinity_main, &set) == EINVAL);
    ZASSERT(!pthread_attr_destroy(&attr));
}
#endif

int main()
{
    struct sched_param param = { .sched_priority = 0 };
    int error;

    check(SCHED_OTHER, 0);

    ZASSERT(!pthread_setschedparam(pthread_self(), SCHED_BATCH, &param));
    check(SCHED_BATCH, 0);
    ZASSERT(!pthread_setschedparam(pthread_self(), SCHED_OTHER, &param));
    check(SCHED_OTHER, 0);
    ZASSERT(!pthread_setschedprio(pthread_self(), 0));

    /* The result is the error number. */
    errno = 0;
    param.sched_priority = 1000;
    ZASSERT(pthread_setschedparam(pthread_self(), SCHED_OTHER, &param) == EINVAL);
    ZASSERT(pthread_setschedprio(pthread_self(), 1000) == EINVAL);
#ifndef __GLIBC__
    ZASSERT(!errno);
#endif
    check(SCHED_OTHER, 0);

    ZASSERT(!create(SCHED_OTHER, 0));

    /* Real-time policies need privileges. */
    error = create(SCHED_FIFO, 1);
    zprintf("pthread_create with SCHED_FIFO: %d\n", error);
    ZASSERT(!error || error == EPERM);
    param.sched_priority = 1;
    error = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    zprintf("pthread_setschedparam with SCHED_FIFO: %d\n", error);
    ZASSERT(!error || error == EPERM);
    if (!error) {
        ZASSERT(!pthread_setschedprio(pthread_self(), 2));
        check(SCHED_FIFO, 2);
    }

#ifdef __GLIBC__
    test_affinity();
#endif

    zprintf("pthread scheduling ok\n");
    return 0;
}
