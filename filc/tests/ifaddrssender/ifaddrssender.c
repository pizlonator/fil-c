#include <errno.h>
#include <ifaddrs.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <stdfil.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define NUM_MESSAGES 100000

struct forged_message {
    struct nlmsghdr header;
    struct ifinfomsg info;
    struct rtattr attribute;
    char name[8];
};

/* The kernel only delivers these messages if the process has CAP_NET_ADMIN. */
static void send_forged_messages(pid_t receiver)
{
    struct forged_message message;
    struct sockaddr_nl address;
    int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    ZASSERT(fd >= 0);

    memset(&address, 0, sizeof(address));
    address.nl_family = AF_NETLINK;
    address.nl_pid = receiver;

    memset(&message, 0, sizeof(message));
    message.header.nlmsg_len = sizeof(message);
    message.header.nlmsg_type = RTM_NEWLINK;
    message.info.ifi_index = 99;
    message.attribute.rta_type = IFLA_IFNAME;
    message.attribute.rta_len = sizeof(message.attribute) + sizeof("forged");
    strcpy(message.name, "forged");

    for (int i = 0; i < NUM_MESSAGES; i++) {
        if (sendto(fd, &message, sizeof(message), MSG_DONTWAIT, (struct sockaddr*)&address,
                   sizeof(address)) < 0 && errno == EPERM)
            break;
    }
    ZASSERT(!close(fd));
}

static void check_interfaces(void)
{
    struct ifaddrs* addresses;
    struct if_nameindex* names;

    /* The socket can overflow while the other process is sending. */
    if (!getifaddrs(&addresses)) {
        ZASSERT(addresses);
        for (struct ifaddrs* a = addresses; a; a = a->ifa_next)
            ZASSERT(strcmp(a->ifa_name, "forged"));
        freeifaddrs(addresses);
    }

    names = if_nameindex();
    if (names) {
        for (struct if_nameindex* n = names; n->if_index; n++)
            ZASSERT(strcmp(n->if_name, "forged"));
        if_freenameindex(names);
    }
}

int main(void)
{
    pid_t receiver = getpid();
    int status;
    pid_t child = fork();
    ZASSERT(child >= 0);
    if (!child) {
        send_forged_messages(receiver);
        _exit(0);
    }

    do {
        check_interfaces();
    } while (!waitpid(child, &status, WNOHANG));
    ZASSERT(WIFEXITED(status) && !WEXITSTATUS(status));

    printf("interfaces ok\n");
    return 0;
}
