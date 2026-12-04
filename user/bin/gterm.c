#include "ulibc.h"
#include "gui.h"

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    int fd = gui_connect();
    if (fd < 0) {
        dprintf(STDERR_FILENO, "gterm: no desktop (%s)\n", GUI_SOCKET);
        return 1;
    }
    gui_close(fd);
    dprintf(STDERR_FILENO, "gterm: not built yet\n");
    return 1;
}
