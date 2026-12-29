#include <errno.h>
#include <fcntl.h>
#include <stdfil.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fanotify.h>
#include <unistd.h>

#ifndef FAN_REPORT_FID
#define FAN_REPORT_FID 0x200
#endif

int main()
{
    ZASSERT(fanotify_mark(-1, FAN_MARK_ADD, FAN_MODIFY, AT_FDCWD, "/tmp") == -1);
    ZASSERT(errno == EBADF);

    /* Without CAP_SYS_ADMIN, this needs Linux 5.13 and FAN_REPORT_FID. Containers often forbid it. */
    int fd = fanotify_init(FAN_CLASS_NOTIF | FAN_CLOEXEC | FAN_REPORT_FID, 0);
    if (fd < 0) {
        zprintf("fanotify_init: %s\n", strerror(errno));
        ZASSERT(errno == EPERM || errno == EINVAL || errno == ENOSYS);
        zprintf("fanotify ok\n");
        return 0;
    }

    char name[] = "/tmp/filc-fanotify-XXXXXX";
    int file = mkstemp(name);
    ZASSERT(file >= 0);
    if (fanotify_mark(fd, FAN_MARK_ADD, FAN_MODIFY, AT_FDCWD, name)) {
        /* Some file systems have no file handles. */
        zprintf("fanotify_mark: %s\n", strerror(errno));
        ZASSERT(errno == ENODEV || errno == EOPNOTSUPP || errno == EXDEV);
    } else {
        ZASSERT(write(file, "x", 1) == 1);
        union {
            struct fanotify_event_metadata event;
            char bytes[4096];
        } u;
        ssize_t size = read(fd, &u, sizeof(u));
        ZASSERT(size >= (ssize_t)sizeof(u.event));
        ZASSERT(u.event.vers == FANOTIFY_METADATA_VERSION);
        ZASSERT(u.event.mask & FAN_MODIFY);
        zprintf("got the event\n");
        ZASSERT(!fanotify_mark(fd, FAN_MARK_REMOVE, FAN_MODIFY, file, NULL));
    }
    ZASSERT(!fanotify_mark(fd, FAN_MARK_FLUSH, 0, AT_FDCWD, NULL));
    ZASSERT(!unlink(name));
    ZASSERT(!close(file));
    ZASSERT(!close(fd));
    zprintf("fanotify ok\n");
    return 0;
}
