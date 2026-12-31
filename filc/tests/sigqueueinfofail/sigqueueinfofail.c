#include <signal.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

int main()
{
    /* A siginfo_t has 128 bytes. */
    void* info = calloc(1, 64);
    syscall(SYS_rt_sigqueueinfo, getpid(), SIGUSR1, info);
    return 0;
}
