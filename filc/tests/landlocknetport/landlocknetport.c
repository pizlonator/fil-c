/* LANDLOCK_RULE_NET_PORT must reach the kernel: afterwards one TCP port is allowed and every other
   one is refused with EACCES. */

#include <arpa/inet.h>
#include <errno.h>
#include <linux/landlock.h>
#include <netinet/in.h>
#include <stdfil.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

/* As in <linux/landlock.h> since Linux 6.7. Written out, so that the test also builds with older
   headers. */
#define RULE_NET_PORT 2
#define ACCESS_NET_CONNECT_TCP 2ULL
struct ruleset_attr {
    unsigned long long handled_access_fs;
    unsigned long long handled_access_net;
};
struct net_port_attr {
    unsigned long long allowed_access;
    unsigned long long port;
};

static int connect_errno(unsigned short port)
{
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(port),
                                .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    ZASSERT(fd >= 0);
    errno = 0;
    int result = connect(fd, (struct sockaddr*)&addr, sizeof(addr)) ? errno : 0;
    close(fd);
    return result;
}

static int add_rule(int ruleset, int type, const void* rule)
{
    return (int)syscall(SYS_landlock_add_rule, ruleset, type, rule, 0U);
}

int main(void)
{
    int version = (int)syscall(SYS_landlock_create_ruleset, NULL, 0UL,
                               LANDLOCK_CREATE_RULESET_VERSION);
    if (version < 4) {
        printf("landlock ok: no rules for ports in this kernel\n");
        return 0;
    }

    struct ruleset_attr attr = { .handled_access_net = ACCESS_NET_CONNECT_TCP };
    int ruleset = (int)syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0U);
    ZASSERT(ruleset >= 0);

    struct net_port_attr rule = { .allowed_access = ACCESS_NET_CONNECT_TCP, .port = 1 };
    ZASSERT(!add_rule(ruleset, RULE_NET_PORT, &rule));

    /* The kernel sees the values: it refuses a port that cannot exist, and an empty rule. */
    rule.port = 65536;
    ZASSERT(add_rule(ruleset, RULE_NET_PORT, &rule) == -1);
    ZASSERT(errno == EINVAL);
    rule.port = 1;
    rule.allowed_access = 0;
    ZASSERT(add_rule(ruleset, RULE_NET_PORT, &rule) == -1);
    ZASSERT(errno == ENOMSG);

    /* A kind of rule that Fil-C does not know is still refused. */
    ZASSERT(add_rule(ruleset, 1000, &rule) == -1);
    ZASSERT(errno == ENOSYS);

    ZASSERT(!prctl(PR_SET_NO_NEW_PRIVS, 1UL, 0UL, 0UL, 0UL));
    ZASSERT(!syscall(SYS_landlock_restrict_self, ruleset, 0U));
    close(ruleset);

    ZASSERT(connect_errno(1) != EACCES);
    ZASSERT(connect_errno(2) == EACCES);

    printf("landlock ok\n");
    return 0;
}
