#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdfil.h>

/* With the soft stack limit at RLIM_INFINITY (`ulimit -s unlimited`), every program used to fail
   an assertion in filc_start_program before reaching main. Set the soft limit to infinity and run
   this program again: the child must reach main. A finite hard limit leaves nothing to test. */

int main(int argc, char** argv)
{
    if (argc > 1 && !strcmp(argv[1], "child")) {
        printf("child reached main\n");
        return 0;
    }

    struct rlimit rlim;
    ZASSERT(!getrlimit(RLIMIT_STACK, &rlim));
    if (rlim.rlim_max != RLIM_INFINITY) {
        printf("hard stack limit is finite, nothing to test\n");
        printf("stackunlimited ok\n");
        return 0;
    }
    rlim.rlim_cur = RLIM_INFINITY;
    ZASSERT(!setrlimit(RLIMIT_STACK, &rlim));

    fflush(stdout);
    pid_t pid = fork();
    ZASSERT(pid >= 0);
    if (!pid) {
        execl("/proc/self/exe", argv[0], "child", (char*)NULL);
        _exit(42);
    }
    int status;
    ZASSERT(waitpid(pid, &status, 0) == pid);
    ZASSERT(WIFEXITED(status));
    ZASSERT(!WEXITSTATUS(status));
    printf("stackunlimited ok\n");
    return 0;
}
