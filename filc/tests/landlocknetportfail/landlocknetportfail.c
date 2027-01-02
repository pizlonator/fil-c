/* Only the first half of the rule lies inside the object: must stop before the kernel reads it. The
   ruleset need not exist, so this does not depend on the kernel. */

#include <stdfil.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "utils.h"

int main(void)
{
    char* half = opaque((char*)malloc(16) + 8); /* struct landlock_net_port_attr has 16 bytes */
    syscall(SYS_landlock_add_rule, 1000, 2 /* LANDLOCK_RULE_NET_PORT */, half, 0U);
    return 0;
}
