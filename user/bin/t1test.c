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

/* --- Heap allocator under load ---
 *
 * Blocks of many sizes are taken, freed in another order and taken again,
 * grown and shrunk: what was written into one must come back whole, and
 * once all are freed the heap is one run again.  Then the compiler's load,
 * blocks that are only taken: taking one must not look through the blocks
 * a program holds, or a few hundred thousand of them take minutes. */

static uint32_t rnd(uint32_t *s) {
    *s = *s * 1103515245u + 12345u;
    return (*s >> 8) & 0xFFFFFF;
}

static void fill_block(uint8_t *p, size_t n, uint8_t f) {
    for (size_t k = 0; k < n; k++) {
        p[k] = (uint8_t)(f + k);
    }
}

static int whole(const uint8_t *p, size_t n, uint8_t f) {
    for (size_t k = 0; k < n; k++) {
        if (p[k] != (uint8_t)(f + k)) {
            return 0;
        }
    }
    return 1;
}

static int test_heap_stress(void) {
    enum { N = 2000, ROUNDS = 4000, MANY = 300000 };
    static uint8_t *blk[N];
    static size_t len[N];
    static uint8_t fill[N];
    uint32_t s = 12345;
    uint8_t *start = sbrk(0);

    for (int round = 0; round < ROUNDS; round++) {
        int i = (int)(rnd(&s) % N);
        if (blk[i]) {
            /* what is kept is whole, or the allocator wrote over it */
            if (!whole(blk[i], len[i], fill[i])) {
                printf("FAIL: a kept block of %lu bytes was written over\n",
                       (unsigned long)len[i]);
                return 1;
            }
            free(blk[i]);
            blk[i] = NULL;
        }
        size_t n = rnd(&s) % 5000;
        if (!n) {
            continue;
        }
        blk[i] = malloc(n);
        if (!blk[i]) {
            printf("FAIL: malloc(%lu) gave nothing\n", (unsigned long)n);
            return 1;
        }
        fill[i] = (uint8_t)rnd(&s);
        fill_block(blk[i], n, fill[i]);
        len[i] = n;
        uint32_t r = rnd(&s) % 8;
        if (r < 2) {
            /* grown: what was written stays, and the rest is the block's */
            size_t m = n + rnd(&s) % 3000 + 1;
            uint8_t *q = realloc(blk[i], m);
            if (!q) {
                printf("FAIL: realloc(%lu) gave nothing\n", (unsigned long)m);
                return 1;
            }
            fill_block(q + n, m - n, (uint8_t)(fill[i] + n));
            blk[i] = q;
            len[i] = m;
        } else if (r == 2) {
            /* shrunk: the head stays */
            size_t m = n / 2 + 1;
            uint8_t *q = realloc(blk[i], m);
            if (!q) {
                printf("FAIL: realloc(%lu) gave nothing\n", (unsigned long)m);
                return 1;
            }
            blk[i] = q;
            len[i] = m;
        }
    }
    for (int i = 0; i < N; i++) {
        if (blk[i]) {
            if (!whole(blk[i], len[i], fill[i])) {
                printf("FAIL: a kept block of %lu bytes was written over at the end\n",
                       (unsigned long)len[i]);
                return 1;
            }
            free(blk[i]);
            blk[i] = NULL;
        }
    }

    /* All freed: one run, nearly as wide as the heap grew, and none of it
     * asked of the system */
    uint8_t *top = sbrk(0);
    size_t wide = (size_t)(top - start) - 4096;
    uint8_t *big = malloc(wide);
    if (!big) {
        printf("FAIL: the freed heap has no run of %lu bytes\n", (unsigned long)wide);
        return 1;
    }
    if (sbrk(0) != (void *)top) {
        printf("FAIL: the heap grew for a block it had room for\n");
        return 1;
    }
    fill_block(big, wide, 0x5A);
    if (!whole(big, wide, 0x5A)) {
        printf("FAIL: the wide block is not whole\n");
        return 1;
    }
    free(big);

    /* A block freed twice is freed once: the blocks after it lie one beside
     * the other, each whole */
    uint8_t *twice = malloc(1000);
    if (!twice) {
        printf("FAIL: malloc(1000) gave nothing\n");
        return 1;
    }
    free(twice);
    free(twice);
    uint8_t *x = malloc(wide);
    uint8_t *y = malloc(1000);
    if (!x || !y) {
        printf("FAIL: no blocks after a block was freed twice\n");
        return 1;
    }
    fill_block(x, wide, 0x33);
    fill_block(y, 1000, 0x77);
    if (!whole(x, wide, 0x33) || !whole(y, 1000, 0x77)) {
        printf("FAIL: blocks overlap after a block was freed twice\n");
        return 1;
    }
    free(x);
    free(y);

    /* The compiler's load: 300,000 blocks, none freed while they are
     * taken.  A walk over the blocks held for each one taken came to
     * two minutes on the hardware; twenty seconds leave room for a
     * slower machine and for the emulator */
    static uint8_t *kept[MANY];
    int64_t t0 = uptime_ms();
    for (int i = 0; i < MANY; i++) {
        kept[i] = malloc(16);
        if (!kept[i]) {
            printf("FAIL: malloc(16) gave nothing at %d\n", i);
            return 1;
        }
        fill_block(kept[i], 16, (uint8_t)i);
    }
    int64_t ms = uptime_ms() - t0;
    if (ms > 20000) {
        printf("FAIL: %d blocks kept took %lu ms\n", MANY, (unsigned long)ms);
        return 1;
    }
    for (int i = 0; i < MANY; i++) {
        if (!whole(kept[i], 16, (uint8_t)i)) {
            printf("FAIL: a kept block was written over\n");
            return 1;
        }
        free(kept[i]);
    }
    puts("[t1test] PASS heap_stress");
    return 0;
}

/* A child that is still dying when its parent dies is init's to reap.  The
 * child holds 96 MiB, so that its end, which lets them go, takes a while: it
 * says it is ending and ends, and the parent, told so, ends at once.  On the
 * kernel before the fix, the end of a parent handed to init the children it
 * had that were not dying, and a child that was, a compiler's stage with its
 * pages going while its driver was killed, became a zombie with a parent that
 * was no more: nothing reaped it, and `kill` found it for ever.  Eight times,
 * for the two ends have to overlap.  More CPUs than one, for that. */
static int test_orphan_dying(void) {
    struct malix_meminfo mi;
    int left = 0;
    for (int round = 1; round <= 8; round++) {
        int told[2];
        if (pipe(told) < 0) {
            printf("FAIL: pipe\n");
            return 1;
        }
        pid_t parent = fork();
        if (parent < 0) {
            printf("FAIL: fork\n");
            return 1;
        }
        if (meminfo(&mi) < 0) {
            printf("FAIL: meminfo\n");
            return 1;
        }
        uint64_t free0 = mi.free_pages;
        if (parent == 0) {
            int ready[2];
            if (pipe(ready) < 0) {
                exit(2);
            }
            pid_t child = fork();
            if (child == 0) {
                size_t len = (size_t)96 << 20;
                uint8_t *m = (uint8_t *)mmap(NULL, len, PROT_READ | PROT_WRITE,
                                             MAP_PRIVATE | MAP_ANONYMOUS);
                if (m == MAP_FAILED) {
                    exit(3);
                }
                for (size_t off = 0; off < len; off += 4096) {
                    m[off] = 1;
                }
                write(ready[1], "y", 1);
                exit(0); /* its pages go one by one: a while */
            }
            char b;
            read(ready[0], &b, 1);
            write(told[1], &child, sizeof(child));
            exit(0);
        }
        pid_t child = 0;
        read(told[0], &child, sizeof(child));
        int status = 0;
        waitpid(parent, &status, 0);
        /* The child ends for as long as its pages take, and `kill` does not
         * find it while it does; when its pages are back it is done, and
         * then it is reaped by init, or is a zombie that stays. */
        int back = 0;
        for (int i = 0; i < 300; i++) {
            if (meminfo(&mi) < 0 || mi.free_pages >= free0) {
                back = 1;
                break;
            }
            msleep(50);
        }
        if (!back) {
            printf("FAIL: round %d: the child's pages did not come back\n", round);
            return 1;
        }
        msleep(300);
        if (kill(child, 0) == 0) {
            left++;
            printf("FAIL: round %d: the child %d, dying as its parent died, is there still\n",
                   round, (int)child);
        }
    }
    if (left) {
        return 1;
    }
    puts("[t1test] PASS orphan_dying");
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "hang") == 0) {
        puts("[t1test] sleeping...");
        msleep(30000);
        puts("[t1test] woke without signal");
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "orphan") == 0) {
        return test_orphan_dying();
    }
    if (test_heap_and_mmap() != 0) return 1;
    if (test_heap_stress() != 0) return 1;
    if (test_cow_fork() != 0) return 1;
    if (test_signals_and_wnohang() != 0) return 1;
    if (test_file_modes_and_times() != 0) return 1;
    puts("[t1test] ALL PASS");
    return 0;
}
