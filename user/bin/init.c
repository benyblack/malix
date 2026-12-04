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

/* True when the boot command line carries `token` as a whole word */
static int cmdline_has_token(const char *token) {
    int fd = open("/proc/cmdline", O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    char buf[256];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return 0;
    }
    buf[n] = '\0';

    size_t tlen = 0;
    while (token[tlen] != '\0') {
        tlen++;
    }
    size_t i = 0;
    while (buf[i] != '\0') {
        /* skip separators between tokens */
        while (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\n' ||
               buf[i] == '\r') {
            i++;
        }
        size_t start = i;
        while (buf[i] != '\0' && buf[i] != ' ' && buf[i] != '\t' &&
               buf[i] != '\n' && buf[i] != '\r') {
            i++;
        }
        if (i - start == tlen) {
            size_t j = 0;
            int same = 1;
            while (j < tlen) {
                if (buf[start + j] != token[j]) {
                    same = 0;
                    break;
                }
                j++;
            }
            if (same) {
                return 1;
            }
        }
    }
    return 0;
}

/* The desktop session: started once from the boot command line ("desktop"
 * token) and never restarted when it exits; only the shell's exit makes
 * init respawn anything. */
static void start_desktop(void) {
    if (!cmdline_has_token("desktop")) {
        return;
    }
    pid_t pid = fork();
    if (pid < 0) {
        dprintf(STDERR_FILENO, "init: desktop fork failed\n");
        return;
    }
    if (pid == 0) {
        char *argv[] = { "/bin/desktop", "gterm", NULL };
        exec("/bin/desktop", argv);
        dprintf(STDERR_FILENO, "init: exec /bin/desktop failed\n");
        exit(1);
    }
    printf("[init] desktop session started (pid %ld, /bin/desktop gterm)\n",
           (long)pid);
}

int main(void) {
    print_motd();
    start_desktop();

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

        /* Reap children until our shell exits, then respawn; the desktop
         * (and anything else it spawns) is reaped here without a restart */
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
