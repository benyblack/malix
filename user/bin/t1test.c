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
    puts("[t1test] ALL PASS");
    return 0;
}
