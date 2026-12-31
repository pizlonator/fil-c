/* SETxID functions which only have to change the local thread and
   none of the possible other threads.  */
#include <pizlonated_syscalls.h>

#define local_seteuid(id) zsys_setresuid (-1, id, -1)
#define local_setegid(id) zsys_setresgid (-1, id, -1)
