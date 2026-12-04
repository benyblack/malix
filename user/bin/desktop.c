#include "ulibc.h"

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    int fd = open("/dev/fb0", O_RDWR);
    if (fd < 0) {
        dprintf(STDERR_FILENO, "desktop: no display device (/dev/fb0)\n");
        return 1;
    }
    close(fd);
    dprintf(STDERR_FILENO, "desktop: not built yet\n");
    return 1;
}
