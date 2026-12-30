#define _GNU_SOURCE
#include <pizlonated_runtime.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdfil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

#define STACK_SIZE 65536
#define NUM_FIBERS 32
#define NUM_THREADS 6
#define NUM_ROUNDS 300

struct node {
    struct node* next;
    char text[32];
};

struct fiber {
    ucontext_t context;
    ucontext_t* scheduler;
    struct fiber* next;
    void (*function)(struct fiber*);
    int id;
    bool done;
};

/* Different variables, so that no compiler can reuse the value of another one. */
static __thread int first_variable;
static __thread int second_variable;
static __thread int third_variable;
static __thread struct fiber* starting_fiber;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct fiber* queue_head;
static struct fiber* queue_tail;
static atomic_int num_unfinished;
static atomic_ulong num_moves;

static void trampoline(void)
{
    struct fiber* fiber = starting_fiber;
    fiber->function(fiber);
    fiber->done = true;
    swapcontext(&fiber->context, fiber->scheduler);
    ZASSERT(!"resumed a fiber that is done");
}

static struct fiber* create_fiber(void (*function)(struct fiber*), int id)
{
    struct fiber* fiber = calloc(1, sizeof(struct fiber));
    ZASSERT(!getcontext(&fiber->context));
    fiber->function = function;
    fiber->id = id;
    fiber->context.uc_stack.ss_sp = malloc(STACK_SIZE);
    fiber->context.uc_stack.ss_size = STACK_SIZE;
    makecontext(&fiber->context, trampoline, 0);
    return fiber;
}

static __attribute__((noinline)) void yield(struct fiber* fiber)
{
    ZASSERT(!swapcontext(&fiber->context, fiber->scheduler));
}

static __attribute__((noinline)) void resume(struct fiber* fiber)
{
    ucontext_t context;
    fiber->scheduler = &context;
    starting_fiber = fiber;
    ZASSERT(!swapcontext(&context, &fiber->context));
}

static __attribute__((noinline)) void set_variables(int value)
{
    first_variable = value;
    second_variable = value;
    third_variable = value;
}

/* The address of the second variable must not be derived from the first thread. */
static __attribute__((noinline)) void check_thread_locals(struct fiber* fiber)
{
    int before = first_variable;
    void* self_before = zthread_self();
    unsigned id_before = zthread_self_id();
    ZASSERT((int)id_before == gettid());
    yield(fiber);
    ZASSERT((int)zthread_self_id() == gettid());
    ZASSERT((zthread_self() == self_before) == (zthread_self_id() == id_before));
    ZASSERT((second_variable == before) == (zthread_self_id() == id_before));
    if (second_variable != before)
        atomic_fetch_add(&num_moves, 1);
}

static void run_fiber(struct fiber* fiber)
{
    struct node* list = NULL;
    for (int round = 0; round < NUM_ROUNDS; ++round) {
        struct node* node = malloc(sizeof(struct node));
        snprintf(node->text, sizeof(node->text), "%d %d", fiber->id, round);
        node->next = list;
        list = node;
        check_thread_locals(fiber);
        if (round % 50 != 49)
            continue;
        for (int i = round; list; list = list->next, --i) {
            char text[32];
            snprintf(text, sizeof(text), "%d %d", fiber->id, i);
            ZASSERT(!strcmp(list->text, text));
        }
        zgc_request_fresh();
    }
}

static void enqueue(struct fiber* fiber)
{
    pthread_mutex_lock(&lock);
    fiber->next = NULL;
    if (queue_tail)
        queue_tail->next = fiber;
    else
        queue_head = fiber;
    queue_tail = fiber;
    pthread_mutex_unlock(&lock);
}

static struct fiber* dequeue(void)
{
    pthread_mutex_lock(&lock);
    struct fiber* fiber = queue_head;
    if (fiber) {
        queue_head = fiber->next;
        if (!queue_head)
            queue_tail = NULL;
    }
    pthread_mutex_unlock(&lock);
    return fiber;
}

static void* run_scheduler(void* arg)
{
    set_variables((int)(long)arg);
    while (atomic_load(&num_unfinished)) {
        struct fiber* fiber = dequeue();
        if (!fiber) {
            usleep(10);
            continue;
        }
        resume(fiber);
        if (fiber->done)
            atomic_fetch_sub(&num_unfinished, 1);
        else
            enqueue(fiber);
    }
    return NULL;
}

static void test_many_fibers(void)
{
    pthread_t threads[NUM_THREADS];
    atomic_store(&num_unfinished, NUM_FIBERS);
    for (int i = 0; i < NUM_FIBERS; ++i)
        enqueue(create_fiber(run_fiber, i));
    for (long i = 0; i < NUM_THREADS; ++i)
        ZASSERT(!pthread_create(&threads[i], NULL, run_scheduler, (void*)(i + 1)));
    for (int i = 0; i < NUM_THREADS; ++i)
        ZASSERT(!pthread_join(threads[i], NULL));
    ZASSERT(atomic_load(&num_moves));
}

static void keep_string(struct fiber* fiber)
{
    char* string = strdup("still here");
    first_variable++;
    yield(fiber);
    ZASSERT(third_variable == 200);
    ZASSERT(!strcmp(string, "still here"));
}

static void* resume_once(void* arg)
{
    set_variables(100);
    resume(arg);
    return NULL;
}

/* The thread that started the fiber no longer exists when the fiber continues. */
static void test_exited_thread(void)
{
    pthread_t thread;
    struct fiber* fiber = create_fiber(keep_string, 0);
    set_variables(200);
    ZASSERT(!pthread_create(&thread, NULL, resume_once, fiber));
    ZASSERT(!pthread_join(thread, NULL));
    zgc_request_and_wait();
    resume(fiber);
    ZASSERT(fiber->done);
}

int main(void)
{
    test_exited_thread();
    test_many_fibers();
    printf("ucontext threads ok\n");
    return 0;
}
