#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdfil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* posix_spawn() opens a pipe to report errors of the child. File actions can use the same file
   descriptor, because the caller does not know about the pipe. */

static int pipe_fd;

/* The first two free file descriptors belong to the pipe. The child gets the second one. */
static void find_pipe_fd(void)
{
    int fds[2];
    ZASSERT(!pipe(fds));
    ZASSERT(!close(fds[0]));
    ZASSERT(!close(fds[1]));
    pipe_fd = fds[1];
}

static int spawn(const char* path, posix_spawn_file_actions_t* actions, const char* mode)
{
    char number[20];
    char* args[] = { "posixspawnpipe", (char*)mode, number, NULL };
    char* env[] = { NULL };
    int status = -1;
    pid_t pid = -1;

    snprintf(number, sizeof(number), "%d", pipe_fd);
    int result = posix_spawn(&pid, path, actions, NULL, args, env);
    if (!result) {
        ZASSERT(waitpid(pid, &status, 0) == pid);
        zprintf("%s: status %d\n", mode, status);
        ZASSERT(!status);
    }
    ZASSERT(!posix_spawn_file_actions_destroy(actions));
    return result;
}

static int child(const char* mode, int fd)
{
    int flags = fcntl(fd, F_GETFD);
    if (!strcmp(mode, "open"))
        return flags;
    return flags != -1 || errno != EBADF;
}

int main(int argc, char** argv)
{
    posix_spawn_file_actions_t actions;

    if (argc == 3)
        return child(argv[1], atoi(argv[2]));

    find_pipe_fd();

    ZASSERT(!posix_spawn_file_actions_init(&actions));
    ZASSERT(!posix_spawn_file_actions_adddup2(&actions, 1, pipe_fd));
    ZASSERT(!spawn("/proc/self/exe", &actions, "open"));

    ZASSERT(!posix_spawn_file_actions_init(&actions));
    ZASSERT(!posix_spawn_file_actions_addopen(&actions, pipe_fd, "/dev/null", O_RDONLY, 0));
    ZASSERT(!spawn("/proc/self/exe", &actions, "open"));

    ZASSERT(!posix_spawn_file_actions_init(&actions));
    ZASSERT(!posix_spawn_file_actions_addclose(&actions, pipe_fd));
    ZASSERT(!spawn("/proc/self/exe", &actions, "closed"));

    /* Errors must still arrive after that. */
    ZASSERT(!posix_spawn_file_actions_init(&actions));
    ZASSERT(!posix_spawn_file_actions_adddup2(&actions, 1, pipe_fd));
    ZASSERT(spawn("/nonexistent/program", &actions, "missing") == ENOENT);

#ifdef __GLIBC__
    ZASSERT(!posix_spawn_file_actions_init(&actions));
    ZASSERT(!posix_spawn_file_actions_addclosefrom_np(&actions, pipe_fd));
    ZASSERT(!spawn("/proc/self/exe", &actions, "closed"));
#endif

    zprintf("posix_spawn pipe ok\n");
    return 0;
}
