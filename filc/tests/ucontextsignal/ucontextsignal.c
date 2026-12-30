#include <signal.h>
#include <stdfil.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>
#include <ucontext.h>

/* Signals that arrive while swapcontext() is switching between a stack at a high address and a stack
   at a low address must not be mistaken for a stack overflow. */

#define NUM_SIGNALS 3000
#define STACK_SIZE (256 * 1024)

static ucontext_t main_context;
static ucontext_t fiber_context;
static volatile sig_atomic_t num_signals;

static void handler(int signum)
{
    ZASSERT(signum == SIGALRM);
    num_signals++;
}

static void fiber_main(void)
{
    for (;;)
        ZASSERT(!swapcontext(&fiber_context, &main_context));
}

int main(void)
{
    struct sigaction action = { .sa_handler = handler, .sa_flags = SA_RESTART };
    struct itimerval timer = { { 0, 50 }, { 0, 50 } };

    ZASSERT(!getcontext(&fiber_context));
    fiber_context.uc_stack.ss_sp = malloc(STACK_SIZE);
    fiber_context.uc_stack.ss_size = STACK_SIZE;
    ZASSERT(fiber_context.uc_stack.ss_sp);
    makecontext(&fiber_context, fiber_main, 0);

    ZASSERT(!sigaction(SIGALRM, &action, NULL));
    ZASSERT(!setitimer(ITIMER_REAL, &timer, NULL));

    while (num_signals < NUM_SIGNALS)
        ZASSERT(!swapcontext(&main_context, &fiber_context));

    printf("ucontext signal ok\n");
    return 0;
}
