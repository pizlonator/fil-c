#include <pizlonated_runtime.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdfil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#define STACK_SIZE 65536
#define NUM_THREADS 64

/* This uses the zthread API because pthread_exit does not work from inside a fiber in glibc. */

struct fibers {
    ucontext_t thread_context;
    ucontext_t fiber_context;
    zweak* weak;
};

static __thread struct fibers* my_fibers;

static struct fibers* create_fibers(void (*function)(void))
{
    struct fibers* fibers = calloc(1, sizeof(struct fibers));
    ZASSERT(!getcontext(&fibers->fiber_context));
    fibers->fiber_context.uc_stack.ss_sp = malloc(STACK_SIZE);
    fibers->fiber_context.uc_stack.ss_size = STACK_SIZE;
    makecontext(&fibers->fiber_context, function, 0);
    my_fibers = fibers;
    return fibers;
}

static void run_threads(void* (*function)(void*), void** args)
{
    void* threads[NUM_THREADS];
    unsigned index;
    for (index = 0; index < NUM_THREADS; ++index) {
        threads[index] = zthread_create(function, args ? args + index : NULL);
        ZASSERT(threads[index]);
    }
    for (index = 0; index < NUM_THREADS; ++index)
        ZASSERT(zthread_join(threads[index], NULL));
}

static _Atomic bool stop_gc;

static void* gc_thread(void* arg)
{
    ZASSERT(!arg);
    while (!stop_gc)
        zgc_request_and_wait();
    return NULL;
}

/* The thread exits on the stack of the fiber, and the context that is suspended on the thread's own
   stack is still reachable. */
static void exit_after_switching_back(void)
{
    char* string = strdup("hello");
    swapcontext(&my_fibers->fiber_context, &my_fibers->thread_context);
    ZASSERT(!strcmp(string, "hello"));
    zthread_exit(string);
}

static void* suspended_thread_context_thread(void* arg)
{
    struct fibers* fibers = create_fibers(exit_after_switching_back);
    *(struct fibers**)arg = fibers;
    ZASSERT(!swapcontext(&fibers->thread_context, &fibers->fiber_context));
    swapcontext(&fibers->thread_context, &fibers->fiber_context);
    ZASSERT(!"Should not be reached");
    return NULL;
}

static void test_suspended_thread_context(void)
{
    void* fibers[NUM_THREADS];
    unsigned index;
    for (index = 0; index < 4; ++index) {
        run_threads(suspended_thread_context_thread, fibers);
        zgc_request_and_wait();
    }
}

/* The thread leaves its own stack for good, and nothing but the thread knows the fiber. */
static void exit_immediately(void)
{
    zthread_exit(NULL);
}

static void* unreachable_fiber_thread(void* arg)
{
    ZASSERT(!arg);
    setcontext(&create_fibers(exit_immediately)->fiber_context);
    ZASSERT(!"Should not be reached");
    return NULL;
}

static void test_unreachable_fiber(void)
{
    unsigned index;
    for (index = 0; index < 300; ++index)
        run_threads(unreachable_fiber_thread, NULL);
}

/* The thread exits while the fiber is suspended. The fiber is still reachable, so the object that
   only the fiber knows about has to stay alive. */
static void allocate_and_switch_back(void)
{
    for (;;) {
        char* volatile string = strdup("hello");
        my_fibers->weak = zweak_new(string);
        swapcontext(&my_fibers->fiber_context, &my_fibers->thread_context);
        ZASSERT(!strcmp(string, "hello"));
    }
}

static void* suspended_fiber_thread(void* arg)
{
    struct fibers* fibers = create_fibers(allocate_and_switch_back);
    unsigned index;
    *(struct fibers**)arg = fibers;
    for (index = zthread_get_id(zthread_self()) % 200 + 1; index--;)
        ZASSERT(!swapcontext(&fibers->thread_context, &fibers->fiber_context));
    return NULL;
}

static void test_suspended_fiber(void)
{
    void* fibers[NUM_THREADS];
    unsigned count;
    unsigned index;
    for (count = 0; count < 200; ++count) {
        run_threads(suspended_fiber_thread, fibers);
        zgc_request_and_wait();
        zgc_request_and_wait();
        for (index = 0; index < NUM_THREADS; ++index)
            ZASSERT(zweak_get(((struct fibers*)fibers[index])->weak));
    }
}

/* The main thread exits while it is running a fiber. */
static void* last_thread(void* main_thread)
{
    unsigned index;
    ZASSERT(zthread_join(main_thread, NULL));
    for (index = 0; index < 10; ++index)
        zgc_request_and_wait();
    printf("ucontext thread exit ok\n");
    fflush(stdout);
    _exit(0);
}

int main()
{
    void* thread;
    pthread_t pthread;
    struct fibers* fibers;

    test_suspended_thread_context();

    thread = zthread_create(gc_thread, NULL);
    ZASSERT(thread);
    test_unreachable_fiber();
    test_suspended_fiber();
    stop_gc = true;
    ZASSERT(zthread_join(thread, NULL));

    fibers = create_fibers(exit_immediately);
    ZASSERT(!pthread_create(&pthread, NULL, last_thread, zthread_self()));
    swapcontext(&fibers->thread_context, &fibers->fiber_context);
    ZASSERT(!"Should not be reached");
    return 1;
}
