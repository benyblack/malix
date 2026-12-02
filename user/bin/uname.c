#include "ulibc.h"

int main(int argc, char **argv) {
    struct malix_utsname u;
    if (uname(&u) < 0) {
        dprintf(STDERR_FILENO, "uname: syscall failed\n");
        return 1;
    }
    if (argc > 1 && strcmp(argv[1], "-a") == 0) {
        printf("%s %s %s %s %s\n",
               u.sysname, u.nodename, u.release, u.version, u.machine);
    } else {
        printf("%s %s %s\n", u.sysname, u.release, u.machine);
    }
    return 0;
}
