#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdfil.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

/* These functions return an error number instead of setting errno. */

static void test_ptsname(void)
{
    char name[100];
    int fd = open("/dev/null", O_RDWR);
    ZASSERT(fd >= 0);
    int result = ptsname_r(fd, name, sizeof(name));
    zprintf("ptsname_r: %d\n", result);
    ZASSERT(result == ENOTTY);
    ZASSERT(!ptsname(fd));
    ZASSERT(errno == ENOTTY);
    ZASSERT(!close(fd));
}

static void test_spawn(void)
{
    /* musl's posix_spawn opens a pipe. The second free file descriptor belongs to it in the child,
       so that a file action cannot use it as a source. In the caller, it is not open. */
    int fds[2];
    ZASSERT(!pipe(fds));
    ZASSERT(!close(fds[0]));
    ZASSERT(!close(fds[1]));

    posix_spawn_file_actions_t actions;
    char* args[] = { "true", NULL };
    char* env[] = { NULL };
    pid_t pid = -1;
    ZASSERT(!posix_spawn_file_actions_init(&actions));
    ZASSERT(!posix_spawn_file_actions_adddup2(&actions, fds[1], 100));
    errno = 0;
    int result = posix_spawn(&pid, "/bin/true", &actions, NULL, args, env);
    zprintf("posix_spawn: %d\n", result);
    ZASSERT(result == EBADF);
    ZASSERT(!posix_spawn_file_actions_destroy(&actions));
}

int main()
{
    test_ptsname();
    test_spawn();
    zprintf("libc error codes ok\n");
    return 0;
}
