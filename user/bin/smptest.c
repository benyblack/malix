#include "ulibc.h"

#define NWORKERS 4

static int test_parallel_cpu_burn(void) {
    pid_t pids[NWORKERS];
    int64_t t_start = uptime_ms();

    for (int i = 0; i < NWORKERS; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            printf("FAIL: parallel_cpu_burn fork %d failed\n", i);
            return 1;
        }
        if (pid == 0) {
            int64_t c_start = uptime_ms();
            pid_t mypid = getpid();
            volatile uint64_t acc = (uint64_t)mypid + (uint64_t)i;
            uint64_t iters = 0;

            /* Burn CPU for ~150 ms doing arithmetic + getpid() */
            while (uptime_ms() - c_start < 150) {
                for (int k = 0; k < 2000; k++) {
                    acc = (acc * 1103515245UL + 12345UL) ^ (uint64_t)k;
                }
                if (getpid() != mypid) {
                    printf("FAIL: worker %d getpid mismatch\n", i);
                    exit(2);
                }
                iters++;
            }

            /* Record our own process ticks from ps() */
            struct malix_procinfo list[32];
            int n = ps(list, 32);
            uint64_t my_ticks = 0;
            uint32_t my_cpu = 0;
            for (int j = 0; j < n; j++) {
                if (list[j].pid == mypid) {
                    my_ticks = list[j].ticks;
                    my_cpu = list[j].cpu_id;
                    break;
                }
            }
            if (iters == 0 || acc == 0xDEADBEEFCAFEBABEUL) {
                exit(3);
            }
            printf("[smptest] worker %d pid=%d cpu=%u ticks=%lu iters=%lu\n",
                   i, mypid, my_cpu, my_ticks, iters);
            exit(0);
        }
        pids[i] = pid;
    }

    for (int i = 0; i < NWORKERS; i++) {
        int st = -1;
        pid_t w = waitpid(pids[i], &st, 0);
        if (w != pids[i] || st != 0) {
            printf("FAIL: worker %d (pid=%d) exited with status=%d (w=%d)\n",
                   i, pids[i], st, w);
            return 1;
        }
    }

    int64_t elapsed = uptime_ms() - t_start;
    printf("[smptest] PASS parallel_cpu_burn (%d workers in %ld ms)\n", NWORKERS, elapsed);
    return 0;
}

static void make_tmp_path(char *buf, pid_t pid, int iter) {
    const char *prefix = "/tmp/smp_";
    int pos = 0;
    while (prefix[pos]) {
        buf[pos] = prefix[pos];
        pos++;
    }
    char num[16];
    int n = 0;
    int v = (int)pid;
    if (v == 0) {
        num[n++] = '0';
    } else {
        while (v > 0) {
            num[n++] = (char)('0' + (v % 10));
            v /= 10;
        }
    }
    while (n > 0) {
        buf[pos++] = num[--n];
    }
    buf[pos++] = '_';
    buf[pos++] = (char)('0' + (iter % 10));
    buf[pos] = '\0';
}

static int stress_worker(int wid) {
    pid_t mypid = getpid();

    /* 1. Concurrent malloc/free + mmap/munmap */
    for (int r = 0; r < 8; r++) {
        size_t sz = (size_t)(256 + ((wid * 73 + r * 131) & 1023));
        uint8_t *p = (uint8_t *)malloc(sz);
        if (!p) {
            printf("FAIL: worker %d malloc(%lu) failed\n", wid, (uint64_t)sz);
            return 1;
        }
        uint8_t pat = (uint8_t)((wid << 4) ^ r ^ 0xA5);
        memset(p, pat, sz);
        for (size_t k = 0; k < sz; k++) {
            if (p[k] != pat) {
                printf("FAIL: worker %d malloc corruption\n", wid);
                free(p);
                return 2;
            }
        }
        free(p);

        uint8_t *m = (uint8_t *)mmap(NULL, 8192, PROT_READ | PROT_WRITE,
                                     MAP_PRIVATE | MAP_ANONYMOUS);
        if (m == MAP_FAILED) {
            printf("FAIL: worker %d mmap failed\n", wid);
            return 3;
        }
        m[0] = pat;
        m[4096] = (uint8_t)(pat ^ 0xFF);
        m[8191] = pat;
        if (m[0] != pat || m[4096] != (uint8_t)(pat ^ 0xFF) || m[8191] != pat) {
            printf("FAIL: worker %d mmap corruption\n", wid);
            munmap(m, 8192);
            return 4;
        }
        if (munmap(m, 8192) != 0) {
            printf("FAIL: worker %d munmap failed\n", wid);
            return 5;
        }
    }

    /* 2. Concurrent fork + pipe + COW across cores */
    for (int r = 0; r < 4; r++) {
        int fds[2];
        if (pipe(fds) < 0) {
            printf("FAIL: worker %d pipe failed\n", wid);
            return 6;
        }

        uint8_t *shared_pg = (uint8_t *)mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                             MAP_PRIVATE | MAP_ANONYMOUS);
        if (shared_pg == MAP_FAILED) {
            close(fds[0]);
            close(fds[1]);
            return 7;
        }
        shared_pg[0] = 0x33;

        pid_t gpid = fork();
        if (gpid < 0) {
            printf("FAIL: worker %d nested fork failed\n", wid);
            munmap(shared_pg, 4096);
            close(fds[0]);
            close(fds[1]);
            return 8;
        }
        if (gpid == 0) {
            close(fds[0]);
            shared_pg[0] = 0x77; /* Trigger COW fault */
            uint8_t msg[32];
            for (int k = 0; k < 32; k++) {
                msg[k] = (uint8_t)(wid * 17 + r * 5 + k);
            }
            if (write(fds[1], msg, sizeof(msg)) != (ssize_t)sizeof(msg)) {
                exit(11);
            }
            close(fds[1]);
            munmap(shared_pg, 4096);
            exit(0);
        }

        close(fds[1]);
        uint8_t rx[32];
        ssize_t got = 0;
        while (got < (ssize_t)sizeof(rx)) {
            ssize_t n = read(fds[0], rx + got, sizeof(rx) - (size_t)got);
            if (n <= 0) {
                break;
            }
            got += n;
        }
        close(fds[0]);

        int gst = -1;
        if (waitpid(gpid, &gst, 0) != gpid || gst != 0) {
            printf("FAIL: worker %d grandchild status=%d\n", wid, gst);
            munmap(shared_pg, 4096);
            return 9;
        }
        if (shared_pg[0] != 0x33) {
            printf("FAIL: worker %d COW parent corrupted (0x%x)\n", wid, shared_pg[0]);
            munmap(shared_pg, 4096);
            return 10;
        }
        munmap(shared_pg, 4096);

        if (got != (ssize_t)sizeof(rx)) {
            printf("FAIL: worker %d pipe short read (%ld)\n", wid, got);
            return 11;
        }
        for (int k = 0; k < 32; k++) {
            uint8_t exp = (uint8_t)(wid * 17 + r * 5 + k);
            if (rx[k] != exp) {
                printf("FAIL: worker %d pipe data mismatch at %d\n", wid, k);
                return 12;
            }
        }
    }

    /* 3. Concurrent open / write / read / unlink on /tmp */
    for (int r = 0; r < 6; r++) {
        char path[64];
        make_tmp_path(path, mypid, r);

        int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC);
        if (fd < 0) {
            printf("FAIL: worker %d open(%s) failed (%d)\n", wid, path, fd);
            return 13;
        }
        char payload[64];
        for (int k = 0; k < 64; k++) {
            payload[k] = (char)('A' + ((wid + r + k) % 26));
        }
        if (write(fd, payload, sizeof(payload)) != (ssize_t)sizeof(payload)) {
            printf("FAIL: worker %d write(%s) failed\n", wid, path);
            close(fd);
            unlink(path);
            return 14;
        }
        close(fd);

        fd = open(path, O_RDONLY);
        if (fd < 0) {
            printf("FAIL: worker %d reopen(%s) failed\n", wid, path);
            unlink(path);
            return 15;
        }
        char rbuf[64];
        ssize_t rn = read(fd, rbuf, sizeof(rbuf));
        close(fd);
        if (rn != (ssize_t)sizeof(rbuf) || memcmp(rbuf, payload, sizeof(rbuf)) != 0) {
            printf("FAIL: worker %d read/verify(%s) mismatch\n", wid, path);
            unlink(path);
            return 16;
        }
        if (unlink(path) != 0) {
            printf("FAIL: worker %d unlink(%s) failed\n", wid, path);
            return 17;
        }
    }

    return 0;
}

static int test_concurrent_stress(void) {
    pid_t pids[NWORKERS];
    for (int i = 0; i < NWORKERS; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            printf("FAIL: concurrent_stress fork %d failed\n", i);
            return 1;
        }
        if (pid == 0) {
            exit(stress_worker(i));
        }
        pids[i] = pid;
    }

    for (int i = 0; i < NWORKERS; i++) {
        int st = -1;
        pid_t w = waitpid(pids[i], &st, 0);
        if (w != pids[i] || st != 0) {
            printf("FAIL: stress worker %d (pid=%d) status=%d (w=%d)\n",
                   i, pids[i], st, w);
            return 1;
        }
    }

    puts("[smptest] PASS concurrent_stress");
    return 0;
}

int main(void) {
    if (test_parallel_cpu_burn() != 0) {
        return 1;
    }
    if (test_concurrent_stress() != 0) {
        return 1;
    }
    puts("[smptest] ALL PASS");
    return 0;
}
