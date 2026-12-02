#include "ulibc.h"

static bool parse_uint(const char *s, int *out) {
    if (!s || !*s) {
        return false;
    }
    int v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        v = v * 10 + (*p - '0');
    }
    *out = v;
    return true;
}

static int parse_signal(const char *arg) {
    const char *s = arg + 1; /* skip '-' */
    if (strcmp(s, "KILL") == 0 || strcmp(s, "SIGKILL") == 0) {
        return SIGKILL;
    }
    if (strcmp(s, "INT") == 0 || strcmp(s, "SIGINT") == 0) {
        return SIGINT;
    }
    if (strcmp(s, "TERM") == 0 || strcmp(s, "SIGTERM") == 0) {
        return SIGTERM;
    }
    if (strcmp(s, "CHLD") == 0 || strcmp(s, "SIGCHLD") == 0) {
        return SIGCHLD;
    }
    int num = 0;
    if (parse_uint(s, &num) && num > 0 && num < NSIG) {
        return num;
    }
    return -1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        dprintf(STDERR_FILENO, "usage: kill [-9|-2|-15] <pid>...\n");
        return 1;
    }

    int sig = SIGTERM;
    int idx = 1;
    if (argv[1][0] == '-' && argv[1][1] != '\0') {
        sig = parse_signal(argv[1]);
        if (sig < 0) {
            dprintf(STDERR_FILENO, "kill: invalid signal %s\n", argv[1]);
            return 1;
        }
        idx = 2;
    }

    if (idx >= argc) {
        dprintf(STDERR_FILENO, "usage: kill [-9|-2|-15] <pid>...\n");
        return 1;
    }

    int rc = 0;
    for (; idx < argc; idx++) {
        int pid = 0;
        if (!parse_uint(argv[idx], &pid) || pid <= 0) {
            dprintf(STDERR_FILENO, "kill: invalid pid %s\n", argv[idx]);
            rc = 1;
            continue;
        }
        int err = kill((pid_t)pid, sig);
        if (err < 0) {
            dprintf(STDERR_FILENO, "kill: cannot signal pid %d (err=%d)\n", pid, err);
            rc = 1;
        }
    }
    return rc;
}
