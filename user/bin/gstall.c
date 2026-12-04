#include "ulibc.h"
#include "gui.h"

/* gstall: connects to the desktop, creates a small window, prints its
 * window title and then sleeps forever WITHOUT reading events.  The
 * desktop must keep running (events queue in the client's outbox) and
 * eventually drop the stalled client.  Used by scripts/test_desktop.py;
 * kill it from the shell when the test is done with it. */

int main(void) {
    int fd = gui_connect();
    if (fd < 0) {
        dprintf(STDERR_FILENO, "gstall: no desktop (%s)\n", GUI_SOCKET);
        return 1;
    }
    if (gui_window(fd, 120, 80, "Stall") < 0) {
        dprintf(STDERR_FILENO, "gstall: cannot talk to the desktop\n");
        return 1;
    }
    printf("gstall: window 'Stall' created, stalling without reading events\n");
    for (;;) {
        msleep(1000);
    }
    return 0;
}
