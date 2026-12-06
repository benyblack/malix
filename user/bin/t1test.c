#include "ulibc.h"

static volatile int sigint_count = 0;

static void on_sigint(int sig) {
    if (sig == SIGINT) {
        sigint_count++;
    }
}

/* The stop signals as they reach a handler: how many times, and which */
static volatile int stop_count = 0;
static volatile int stop_seen = 0;

static void on_stop_signal(int sig) {
    stop_count++;
    stop_seen = sig;
}

static int test_heap_and_mmap(void) {
    uint8_t *a = (uint8_t *)malloc(128);
    uint8_t *b = (uint8_t *)calloc(64, 4);
    if (!a || !b) {
        printf("FAIL: malloc/calloc returned NULL\n");
        return 1;
    }
    for (int i = 0; i < 256; i++) {
        if (b[i] != 0) {
            printf("FAIL: calloc not zeroed\n");
            return 1;
        }
    }
    memset(a, 0xAB, 128);
    a = (uint8_t *)realloc(a, 16384);
    if (!a) {
        printf("FAIL: realloc returned NULL\n");
        return 1;
    }
    for (int i = 0; i < 128; i++) {
        if (a[i] != 0xAB) {
            printf("FAIL: realloc lost data\n");
            return 1;
        }
    }
    free(a);
    free(b);

    uint8_t *m = (uint8_t *)mmap(NULL, 16384, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS);
    if (m == MAP_FAILED) {
        printf("FAIL: mmap failed\n");
        return 1;
    }
    m[0] = 0x42;
    m[16383] = 0x99;
    if (m[0] != 0x42 || m[16383] != 0x99) {
        printf("FAIL: mmap rw mismatch\n");
        return 1;
    }
    if (munmap(m, 16384) != 0) {
        printf("FAIL: munmap failed\n");
        return 1;
    }
    puts("[t1test] PASS heap_and_mmap");
    return 0;
}

static int test_cow_fork(void) {
    size_t sz = 256 * 1024; /* 64 pages */
    uint8_t *buf = (uint8_t *)mmap(NULL, sz, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS);
    if (buf == MAP_FAILED) {
        printf("FAIL: cow mmap\n");
        return 1;
    }
    for (size_t i = 0; i < sz; i += 4096) {
        buf[i] = 0x55;
    }

    struct malix_meminfo before_fork;
    meminfo(&before_fork);

    pid_t pid = fork();
    if (pid < 0) {
        printf("FAIL: cow fork\n");
        return 1;
    }
    if (pid == 0) {
        struct malix_meminfo after_fork;
        meminfo(&after_fork);
        /* COW must NOT copy all 64 pages up front (only page tables + a couple stack pages) */
        uint64_t delta = before_fork.free_pages > after_fork.free_pages
                             ? before_fork.free_pages - after_fork.free_pages
                             : 0;
        if (delta >= 40) {
            printf("FAIL: fork was not COW (consumed %lu pages)\n", delta);
            exit(2);
        }
        /* Mutate every page in child to trigger 64 COW faults */
        for (size_t i = 0; i < sz; i += 4096) {
            buf[i] = 0xAA;
        }
        exit(0);
    }

    int st = -1;
    if (waitpid(pid, &st, 0) != pid || st != 0) {
        printf("FAIL: cow child status=%d\n", st);
        return 1;
    }
    for (size_t i = 0; i < sz; i += 4096) {
        if (buf[i] != 0x55) {
            printf("FAIL: parent COW page %lu corrupted (0x%x)\n", i / 4096, buf[i]);
            return 1;
        }
    }
    munmap(buf, sz);
    puts("[t1test] PASS cow_fork");
    return 0;
}

static int test_signals_and_wnohang(void) {
    /* 1. Custom SIGINT handler + sigreturn */
    sigint_count = 0;
    signal(SIGINT, on_sigint);
    kill(getpid(), SIGINT);
    if (sigint_count != 1) {
        printf("FAIL: sigint handler count=%d\n", sigint_count);
        return 1;
    }
    signal(SIGINT, SIG_DFL);

    /* 2. WNOHANG + SIGKILL on sleeping child */
    pid_t pid = fork();
    if (pid == 0) {
        msleep(10000);
        exit(0);
    }
    int st = 0;
    pid_t w = waitpid(pid, &st, WNOHANG);
    if (w != 0) {
        printf("FAIL: WNOHANG returned %d (expected 0)\n", w);
        return 1;
    }
    if (kill(pid, SIGKILL) != 0) {
        printf("FAIL: kill(SIGKILL)\n");
        return 1;
    }
    w = waitpid(pid, &st, 0);
    if (w != pid || st != 128 + SIGKILL) {
        printf("FAIL: killed child w=%d st=%d\n", w, st);
        return 1;
    }

    /* 3. A handler for a stop signal: it comes once, like any other, and
     * stops nothing.  The kernel used to hand it back at every return from
     * a syscall, so the handler ran again inside itself until the stack
     * gave way. */
    static const int stop_sigs[] = { SIGTSTP, SIGTTIN, SIGTTOU };
    for (int i = 0; i < 3; i++) {
        stop_count = 0;
        stop_seen = 0;
        signal(stop_sigs[i], on_stop_signal);
        kill(getpid(), stop_sigs[i]);
        getpid(); /* one more return from a syscall: nothing more may come */
        if (stop_count != 1 || stop_seen != stop_sigs[i]) {
            printf("FAIL: handler for signal %d ran %d times, saw %d\n",
                   stop_sigs[i], stop_count, stop_seen);
            return 1;
        }
        signal(stop_sigs[i], SIG_DFL);
    }

    puts("[t1test] PASS signals_and_wnohang");
    return 0;
}

/* A file's permission bits and its time of last change, which is what a
 * build tool reads a file by: the bits are what was asked for, less the
 * umask, and the time is taken to the nanosecond, so that a file changed a
 * moment after another was made from it is the newer */
static int stat_mode(const char *path, uint32_t *mode, uint64_t *mtime_ns) {
    struct malix_stat st;
    if (stat(path, &st) != 0) {
        return -1;
    }
    *mode = st.mode;
    *mtime_ns = st.mtime_ns;
    return 0;
}

static int expect_mode(const char *what, const char *path, uint32_t want) {
    uint32_t mode;
    uint64_t mtime_ns;
    if (stat_mode(path, &mode, &mtime_ns) != 0 || mode != want) {
        printf("FAIL: %s: mode %o, wanted %o\n", what, mode, want);
        return 1;
    }
    return 0;
}

static int test_file_modes_and_times(void) {
    const char *f = "/tmp/t1_mode_file";
    unlink(f);
    int fd = open_mode(f, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd < 0 || write(fd, "abc", 3) != 3) {
        printf("FAIL: open_mode 0755 gave %d\n", fd);
        return 1;
    }
    close(fd);
    if (expect_mode("open_mode 0755", f, 0755) != 0) return 1;

    /* the umask of the system is 022: it takes that from what is asked */
    fd = open_mode("/tmp/t1_mode_644", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    close(fd);
    if (expect_mode("open_mode 0666", "/tmp/t1_mode_644", 0644) != 0) return 1;
    fd = open("/tmp/t1_mode_plain", O_WRONLY | O_CREAT | O_TRUNC);
    close(fd);
    if (expect_mode("open", "/tmp/t1_mode_plain", 0644) != 0) return 1;
    unlink("/tmp/t1_mode_644");
    unlink("/tmp/t1_mode_plain");

    /* a directory: 0755 of 0777, and what was asked for when the umask
     * does not reach it */
    unlink("/tmp/t1_mode_dir");
    if (mkdir_mode("/tmp/t1_mode_dir", 0777) != 0 ||
        expect_mode("mkdir_mode 0777", "/tmp/t1_mode_dir", 0755) != 0) return 1;
    unlink("/tmp/t1_mode_dir");
    if (mkdir_mode("/tmp/t1_mode_dir", 0750) != 0 ||
        expect_mode("mkdir_mode 0750", "/tmp/t1_mode_dir", 0750) != 0) return 1;
    unlink("/tmp/t1_mode_dir");

    /* chmod gives the bits as they are, the umask having nothing to do
     * with it, and 0 is a mode too */
    if (chmod(f, 0640) != 0 || expect_mode("chmod 0640", f, 0640) != 0) return 1;
    if (chmod(f, 0) != 0 || expect_mode("chmod 0", f, 0) != 0) return 1;
    if (chmod(f, 04755) != 0 || expect_mode("chmod 4755", f, 04755) != 0) return 1;

    /* utime sets the time to the nanosecond, and to now without one.  Now
     * is where the kernel's epoch puts it, which is the epoch itself for a
     * system that builds itself: so now is compared with now alone */
    uint32_t mode;
    uint64_t t;
    uint64_t when = 1234567890123456789ULL;
    if (utime(f, &when) != 0 || stat_mode(f, &mode, &t) != 0 || t != when) {
        printf("FAIL: utime %lu, the file says %lu\n", when, t);
        return 1;
    }

    /* Two moments one after the other are two times: the clock a file's
     * time comes from runs to the nanosecond, where one to the second
     * would give the two the same */
    uint64_t t2;
    if (utime(f, NULL) != 0 || stat_mode(f, &mode, &t) != 0) return 1;
    if (utime(f, NULL) != 0 || stat_mode(f, &mode, &t2) != 0) return 1;
    if (t2 <= t || t2 - t >= 1000000000ULL) {
        printf("FAIL: two moments %lu and %lu\n", t, t2);
        return 1;
    }

    /* A write is a change: the file is newer for it.  The file is put at
     * the epoch first, which is before now on every clock */
    uint64_t epoch = 0;
    if (utime(f, &epoch) != 0) return 1;
    fd = open(f, O_WRONLY | O_APPEND);
    if (fd < 0 || write(fd, "d", 1) != 1) {
        printf("FAIL: append to %s gave %d\n", f, fd);
        return 1;
    }
    close(fd);
    if (stat_mode(f, &mode, &t) != 0 || t <= epoch) {
        printf("FAIL: a write left the time at %lu\n", t);
        return 1;
    }

    /* what the image came with keeps what its archive said: a program of
     * /bin is 0755 (or whatever the build gave), and never 0 */
    struct malix_stat st;
    if (stat("/bin/sh", &st) != 0 || (st.mode & 0700) != 0700 || st.type != FT_FILE) {
        printf("FAIL: /bin/sh is mode %o\n", st.mode);
        return 1;
    }
    if (stat("/etc/motd", &st) != 0 || (st.mode & 0444) != 0444) {
        printf("FAIL: /etc/motd is mode %o\n", st.mode);
        return 1;
    }

    unlink(f);
    puts("[t1test] PASS file_modes_and_times");
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "hang") == 0) {
        puts("[t1test] sleeping...");
        msleep(30000);
        puts("[t1test] woke without signal");
        return 0;
    }
    if (test_heap_and_mmap() != 0) return 1;
    if (test_cow_fork() != 0) return 1;
    if (test_signals_and_wnohang() != 0) return 1;
    if (test_file_modes_and_times() != 0) return 1;
    puts("[t1test] ALL PASS");
    return 0;
}
