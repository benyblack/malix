#include "ulibc.h"

static void print_motd(void) {
    int fd = open("/etc/motd", O_RDONLY);
    if (fd < 0) {
        return;
    }
    char buf[256];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        write(STDOUT_FILENO, buf, (size_t)n);
    }
    close(fd);
}

int main(void) {
    print_motd();

    for (;;) {
        pid_t pid = fork();
        if (pid < 0) {
            dprintf(STDERR_FILENO, "init: fork failed\n");
            msleep(500);
            continue;
        }
        if (pid == 0) {
            char *argv[] = { "/bin/sh", NULL };
            exec("/bin/sh", argv);
            dprintf(STDERR_FILENO, "init: exec /bin/sh failed\n");
            exit(1);
        }

        /* Reap children until our shell exits, then respawn */
        for (;;) {
            int status = 0;
            pid_t w = waitpid(-1, &status, 0);
            if (w == pid) {
                printf("\n[init] shell exited (status=%d), respawning...\n", status);
                break;
            }
            if (w < 0) {
                break;
            }
        }
    }
}
