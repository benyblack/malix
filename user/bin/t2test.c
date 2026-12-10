#include "ulibc.h"

#define PAGE_SIZE 4096UL
#define PAGE_SHIFT 12UL

/* Phase 2 Track 2 userland test: demand paging, file-backed mmap, and
 * page-cache writeback.  Each check prints "[t2test] PASS <name>"; main
 * finishes with "ALL PASS". */

static uint64_t free_pages_now(void) {
    struct malix_meminfo mi;
    if (meminfo(&mi) < 0) {
        return 0;
    }
    return mi.free_pages;
}

static void hexdump_byte_check_failed(const char *name, size_t idx,
                                      uint8_t got, uint8_t want) {
    printf("FAIL: %s: byte %lu is 0x%02x, expected 0x%02x\n",
           name, (uint64_t)idx, got, want);
}

/* --- 1. Lazy anonymous mmap: VMA creation allocates nothing; touching a
 * sparse region allocates only the touched pages; munmap frees everything --- */
static int test_demand_mmap(void) {
    const uint64_t len = 8UL * 1024UL * 1024UL; /* 8 MiB sparse region */
    uint64_t base = free_pages_now();

    uint8_t *m = mmap(NULL, len, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS);
    if (m == MAP_FAILED) {
        printf("FAIL: demand mmap\n");
        return 1;
    }
    uint64_t after_map = free_pages_now();
    if (base != after_map) {
        printf("FAIL: mmap consumed %lu pages up front (must be lazy)\n",
               base - after_map);
        return 1;
    }

    /* Touch every 64th page: strided sparse access */
    for (uint64_t i = 0; i < len; i += 64UL * PAGE_SIZE) {
        m[i] = (uint8_t)(i >> PAGE_SHIFT);
    }
    for (uint64_t i = 0; i < len; i += 64UL * PAGE_SIZE) {
        if (m[i] != (uint8_t)(i >> PAGE_SHIFT)) {
            printf("FAIL: sparse page %lu corrupted\n", i >> PAGE_SHIFT);
            return 1;
        }
    }
    uint64_t after_touch = free_pages_now();
    uint64_t consumed = base - after_touch;
    /* 8 MiB / 64 = 32 data pages + page-table pages (2 L2 + up to 32 L3) */
    if (consumed < 30 || consumed > 80) {
        printf("FAIL: sparse touch consumed %lu pages (expected 30..80)\n", consumed);
        return 1;
    }

    if (munmap(m, len) != 0) {
        printf("FAIL: munmap\n");
        return 1;
    }
    uint64_t after_unmap = free_pages_now();
    if (after_unmap != base) {
        printf("FAIL: munmap leaked %lu pages\n", base - after_unmap);
        return 1;
    }
    /* Concrete lazy-allocation evidence (page counts, not just PASS/FAIL):
     * mmap() itself must not consume a single page; the sparse touch consumes
     * only the touched data pages plus page tables; munmap frees everything. */
    printf("[t2test] PASS demand_mmap (mmap up front=%lu, sparse touch=%lu pages, "
           "munmap leak=%lu)\n",
           base - after_map, base - after_touch, base - after_unmap);
    return 0;
}

/* --- 2. Lazy brk: growing the heap allocates no pages until touched --- */
static int test_demand_brk(void) {
    const size_t grow = 256UL * 1024UL;
    uint64_t base = free_pages_now();

    uint8_t *old = sbrk(0);
    if (sbrk((intptr_t)grow) == (void *)-1) {
        printf("FAIL: brk grow\n");
        return 1;
    }
    uint64_t after_grow = free_pages_now();
    if (base != after_grow) {
        printf("FAIL: brk consumed %lu pages up front (must be lazy)\n",
               base - after_grow);
        return 1;
    }

    for (size_t i = 0; i < grow; i += PAGE_SIZE) {
        volatile uint8_t *p = old + i;
        *p = (uint8_t)(i >> PAGE_SHIFT);
    }
    for (size_t i = 0; i < grow; i += PAGE_SIZE) {
        if (old[i] != (uint8_t)(i >> PAGE_SHIFT)) {
            printf("FAIL: brk page %lu corrupted\n", i / PAGE_SIZE);
            return 1;
        }
    }

    if (sbrk(-(intptr_t)grow) == (void *)-1) {
        printf("FAIL: brk shrink\n");
        return 1;
    }
    if (free_pages_now() != base) {
        printf("FAIL: brk shrink leaked pages\n");
        return 1;
    }
    puts("[t2test] PASS demand_brk");
    return 0;
}

/* --- 3. Stack auto-growth: 50k-deep recursion with >=64-byte frames --- */
static long stack_walker(long depth, long acc) {
    volatile long frame[7]; /* >= 56 bytes of stack per frame */
    frame[0] = depth;
    frame[6] = acc + depth;
    if (depth <= 0) {
        return frame[6];
    }
    long r = stack_walker(depth - 1, frame[6]);
    return frame[0] == 0 ? -1 : r;
}

static int test_stack_growth(void) {
    uint64_t base = free_pages_now();
    long r = stack_walker(50000, 0);
    if (r != 50000L * 50001L / 2L) {
        printf("FAIL: stack recursion sum=%ld\n", r);
        return 1;
    }
    (void)base; /* stack pages above the current sp stay unmapped by design */

    /* Overflow detection: a child that recurses past the 8 MiB limit must be
     * killed with SIGSEGV on the guard page */
    pid_t pid = fork();
    if (pid == 0) {
        /* 10M frames far exceeds the 8 MiB stack: must die on the guard page */
        stack_walker(10000000L, 0);
        exit(0);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || st != 128 + SIGSEGV) {
        printf("FAIL: guard overflow child st=%d (expected %d)\n", st, 128 + SIGSEGV);
        return 1;
    }
    puts("[t2test] PASS stack_growth");
    return 0;
}

static const char *shared_path = "/tmp/t2shared.bin";
static const size_t shared_len = 3UL * PAGE_SIZE;

/* Read len bytes at file offset off into buf via a fresh sequential handle */
static int file_read_at(const char *path, size_t off, void *buf, size_t len);

static uint8_t pattern_at(size_t i) {
    return (uint8_t)((i * 7UL + 13UL) & 0xFFU);
}

static int fill_pattern_file(const char *path, size_t len) {
    unlink(path);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) {
        printf("FAIL: create %s\n", path);
        return -1;
    }
    uint8_t buf[256];
    for (size_t off = 0; off < len; off += sizeof(buf)) {
        size_t n = len - off > sizeof(buf) ? sizeof(buf) : len - off;
        for (size_t i = 0; i < n; i++) {
            buf[i] = pattern_at(off + i);
        }
        if (write(fd, buf, n) != (ssize_t)n) {
            printf("FAIL: write pattern\n");
            close(fd);
            return -1;
        }
    }
    close(fd);
    return 0;
}

/* --- 4. MAP_SHARED file mmap: visible to read(), to a forked child (both
 * directions), and persisted in the file --- */
static int test_shared_file_mmap(void) {
    if (fill_pattern_file(shared_path, shared_len) < 0) {
        return 1;
    }
    int fd = open(shared_path, O_RDWR);
    if (fd < 0) {
        printf("FAIL: open shared\n");
        return 1;
    }
    uint8_t *m = mmap(NULL, shared_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        printf("FAIL: mmap shared\n");
        return 1;
    }
    if (m[0] != pattern_at(0) || m[4096] != pattern_at(4096)) {
        printf("FAIL: shared map does not show file data\n");
        return 1;
    }

    pid_t pid = fork();
    if (pid == 0) {
        /* Child sees the shared mapping and writes page 1 */
        if (m[4096] != pattern_at(4096)) {
            exit(2);
        }
        for (size_t i = 4096; i < 4100; i++) {
            m[i] = 0xAB;
        }
        exit(0);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || st != 0) {
        printf("FAIL: shared child st=%d\n", st);
        return 1;
    }

    /* Parent must observe the child's write through the mapping... */
    for (size_t i = 4096; i < 4100; i++) {
        if (m[i] != 0xAB) {
            hexdump_byte_check_failed("shared visibility", i, m[i], 0xAB);
            return 1;
        }
    }
    /* ...and through read() on the same file (the child wrote 4 bytes) */
    uint8_t buf[8];
    if (file_read_at(shared_path, 4096, buf, sizeof(buf)) < 0) {
        return 1;
    }
    for (size_t i = 0; i < 4; i++) {
        if (buf[i] != 0xAB) {
            hexdump_byte_check_failed("shared read() visibility", 4096 + i, buf[i], 0xAB);
            return 1;
        }
    }
    for (size_t i = 4; i < sizeof(buf); i++) {
        if (buf[i] != pattern_at(4096 + i)) {
            hexdump_byte_check_failed("shared read() untouched tail", 4096 + i,
                                      buf[i], pattern_at(4096 + i));
            return 1;
        }
    }

    if (munmap(m, shared_len) != 0) {
        printf("FAIL: munmap shared\n");
        return 1;
    }
    close(fd);
    puts("[t2test] PASS shared_file_mmap");
    return 0;
}

static int file_read_at(const char *path, size_t off, void *buf, size_t len) {
    static uint8_t tmp[8192];
    if (off + len > sizeof(tmp)) {
        return -1;
    }
    int f2 = open(path, O_RDONLY);
    if (f2 < 0) {
        printf("FAIL: reopen %s\n", path);
        return -1;
    }
    size_t done = 0;
    while (done < off + len) {
        ssize_t n = read(f2, tmp + done, sizeof(tmp) - done);
        if (n <= 0) {
            break;
        }
        done += (size_t)n;
    }
    close(f2);
    if (done < off + len) {
        return -1;
    }
    memcpy(buf, tmp + off, len);
    return 0;
}

/* --- 5. MAP_PRIVATE: writes break COW and stay invisible to the file --- */
static int test_private_cow_mmap(void) {
    int fd = open(shared_path, O_RDWR);
    if (fd < 0) {
        printf("FAIL: open private\n");
        return 1;
    }
    uint8_t *m = mmap(NULL, shared_len, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (m == MAP_FAILED) {
        printf("FAIL: mmap private (fd=%d)\n", fd);
        return 1;
    }
    if (m[0] != pattern_at(0)) {
        printf("FAIL: private map shows wrong file data\n");
        return 1;
    }
    m[0] = 0xCD;
    m[10] = 0xCE;
    if (m[0] != 0xCD || m[10] != 0xCE) {
        printf("FAIL: private write not visible in mapping\n");
        return 1;
    }

    /* File (and any other mapper) must still see the original bytes */
    uint8_t expect0 = pattern_at(0);
    uint8_t expect10 = pattern_at(10);
    (void)expect10;
    /* read the first page through a fresh shared mapping */
    uint8_t *ro = mmap(NULL, PAGE_SIZE, PROT_READ, MAP_SHARED, fd, 0);
    if (ro == MAP_FAILED) {
        printf("FAIL: mmap ro probe\n");
        return 1;
    }
    if (ro[0] != expect0) {
        printf("FAIL: private write leaked into file (0x%02x)\n", ro[0]);
        return 1;
    }
    munmap(ro, PAGE_SIZE);
    munmap(m, shared_len);
    close(fd);
    puts("[t2test] PASS private_cow_mmap");
    return 0;
}

/* --- 6. msync: dirty MAP_SHARED pages reach the file before the mapping is
 * torn down (also covered end-to-end across reboot by test_ext2.py) --- */
static int test_msync_persist(void) {
    if (fill_pattern_file("/tmp/t2msync.bin", shared_len) < 0) {
        return 1;
    }
    int fd = open("/tmp/t2msync.bin", O_RDWR);
    uint8_t *m = mmap(NULL, shared_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        printf("FAIL: mmap msync\n");
        return 1;
    }
    m[100] = 0x5A;
    m[PAGE_SIZE + 200] = 0xA5;
    if (msync(m, shared_len, MS_SYNC) != 0) {
        printf("FAIL: msync\n");
        return 1;
    }
    munmap(m, shared_len);
    close(fd);

    /* Fresh handle: file shows the synced bytes */
    uint8_t buf[128];
    if (file_read_at("/tmp/t2msync.bin", 0, buf, sizeof(buf)) < 0) {
        printf("FAIL: msync read-back\n");
        return 1;
    }
    if (buf[100] != 0x5A) {
        printf("FAIL: msync offset 100 not in file (0x%02x)\n", buf[100]);
        return 1;
    }
    puts("[t2test] PASS msync_persist");
    return 0;
}

/* --- 7. madvise(MADV_DONTNEED): anon pages reset to zeros; file pages
 * re-fault with the file's data --- */
static int test_madvise(void) {
    uint8_t *a = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS);
    if (a == MAP_FAILED) {
        printf("FAIL: mmap anon madvise\n");
        return 1;
    }
    a[42] = 0x11;
    if (madvise(a, PAGE_SIZE, MADV_DONTNEED) != 0) {
        printf("FAIL: madvise anon\n");
        return 1;
    }
    if (a[42] != 0) {
        printf("FAIL: MADV_DONTNEED anon kept old data\n");
        return 1;
    }
    munmap(a, PAGE_SIZE);

    int fd = open(shared_path, O_RDONLY);
    if (fd < 0) {
        printf("FAIL: open for madvise file test\n");
        return 1;
    }
    uint8_t *f = mmap(NULL, PAGE_SIZE, PROT_READ, MAP_SHARED, fd, 0);
    if (f == MAP_FAILED) {
        printf("FAIL: mmap file madvise\n");
        return 1;
    }
    uint8_t want = pattern_at(50);
    if (f[50] != want) {
        printf("FAIL: file map data mismatch\n");
        return 1;
    }
    if (madvise(f, PAGE_SIZE, MADV_DONTNEED) != 0) {
        printf("FAIL: madvise file\n");
        return 1;
    }
    if (f[50] != want) {
        printf("FAIL: MADV_DONTNEED file lost file data\n");
        return 1;
    }
    munmap(f, PAGE_SIZE);
    close(fd);
    puts("[t2test] PASS madvise_dontneed");
    return 0;
}

/* --- 8. fork COW after lazy allocation: writes in either side stay private,
 * including pages first touched after the fork --- */
static int test_fork_cow_lazy(void) {
    uint8_t *m = mmap(NULL, 2UL * PAGE_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS);
    if (m == MAP_FAILED) {
        printf("FAIL: mmap cowlazy\n");
        return 1;
    }
    m[0] = 0x42; /* parent materializes page 0 before the fork */

    pid_t pid = fork();
    if (pid == 0) {
        msleep(200); /* let the parent write page 1 first */
        if (m[0] != 0x42) {
            exit(2);
        }
        if (m[PAGE_SIZE] != 0) { /* parent's post-fork write must be invisible */
            exit(3);
        }
        m[0] = 0x77; /* child COW-write */
        exit(0);
    }
    int st = 0;
    m[PAGE_SIZE] = 0x99; /* parent writes page 1 after the fork */
    if (waitpid(pid, &st, 0) != pid || st != 0) {
        printf("FAIL: cowlazy child st=%d\n", st);
        return 1;
    }
    if (m[0] != 0x42) {
        printf("FAIL: child COW write leaked to parent\n");
        return 1;
    }
    if (m[PAGE_SIZE] != 0x99) {
        printf("FAIL: parent post-fork write lost\n");
        return 1;
    }
    munmap(m, 2UL * PAGE_SIZE);
    puts("[t2test] PASS fork_cow_lazy");
    return 0;
}

/* --- 9. A file written again while another process has its page mapped.
 * The page the mapping holds was the file's until the file was truncated,
 * and is not after: the write that follows goes to a page of the file's
 * own, and is the file's still when the mapping is let go.  (The page
 * cache once gave that page, marked dead, to the writer as well, and the
 * mapper's letting go freed it, the write and all.) --- */
static int test_rewrite_under_mapping(void) {
    static uint8_t again[PAGE_SIZE];
    static uint8_t buf[PAGE_SIZE];
    const char *path = "/tmp/t2remap.bin";
    int held[2], go[2];
    if (fill_pattern_file(path, PAGE_SIZE) < 0 || pipe(held) != 0 || pipe(go) != 0) {
        printf("FAIL: rewrite_under_mapping: the file or the pipes\n");
        return 1;
    }
    pid_t mapper = fork();
    if (mapper == 0) {
        close(held[0]);
        close(go[1]);
        int fd = open(path, O_RDONLY);
        uint8_t *m = fd < 0 ? MAP_FAILED
                            : mmap(NULL, PAGE_SIZE, PROT_READ, MAP_PRIVATE, fd, 0);
        char c = m == MAP_FAILED ? 'f' : 'm';
        if (m != MAP_FAILED) {
            volatile uint8_t first = m[0]; /* faulted in: the mapping holds the page */
            (void)first;
        }
        int bad = write(held[1], &c, 1) != 1;
        if (!bad && m != MAP_FAILED) {
            bad = read(go[0], &c, 1) != 1;
            munmap(m, PAGE_SIZE);
        }
        if (fd >= 0) {
            close(fd);
        }
        exit(bad ? 2 : 0);
    }
    close(held[1]);
    close(go[0]);
    char c = 0;
    int bad = read(held[0], &c, 1) != 1 || c != 'm';
    int fd = bad ? -1 : open(path, O_WRONLY | O_TRUNC);
    if (fd < 0) {
        bad = 1;
    }
    if (!bad) {
        for (size_t i = 0; i < sizeof(again); i++) {
            again[i] = (uint8_t)~pattern_at(i);
        }
        bad = write(fd, again, sizeof(again)) != (ssize_t)sizeof(again);
        /* the mapping is let go now, before the file is closed */
        if (write(go[1], "g", 1) != 1) {
            bad = 1;
        }
    }
    int st = -1;
    if (waitpid(mapper, &st, 0) != mapper || st != 0) {
        bad = 1;
    }
    if (fd >= 0) {
        close(fd);
    }
    close(held[0]);
    close(go[1]);
    if (!bad) {
        bad = file_read_at(path, 0, buf, sizeof(buf)) != 0;
        for (size_t i = 0; !bad && i < sizeof(buf); i++) {
            if (buf[i] != again[i]) {
                printf("FAIL: rewrite_under_mapping: byte %lu is 0x%02x, and 0x%02x was written to it\n",
                       (uint64_t)i, buf[i], again[i]);
                bad = 1;
            }
        }
    }
    unlink(path);
    if (bad) {
        printf("FAIL: rewrite_under_mapping\n");
        return 1;
    }
    puts("[t2test] PASS rewrite_under_mapping");
    return 0;
}

/* --- 10. A page that a truncate took out of a file is not the file's any
 * more, and is not mapped: the access is SIGBUS, as on Linux.  (It was a
 * page of zeros.)  The mapper's handler leaves with 42. --- */
static void on_bus(int sig) {
    (void)sig;
    exit(42);
}

static int test_cut_page_sigbus(void) {
    const char *path = "/tmp/t2cut.bin";
    int held[2], go[2];
    if (fill_pattern_file(path, 2UL * PAGE_SIZE) < 0 || pipe(held) != 0 || pipe(go) != 0) {
        printf("FAIL: cut_page_sigbus: the file or the pipes\n");
        return 1;
    }
    pid_t mapper = fork();
    if (mapper == 0) {
        close(held[0]);
        close(go[1]);
        signal(SIGBUS, on_bus);
        int fd = open(path, O_RDONLY);
        uint8_t *m = fd < 0 ? MAP_FAILED
                            : mmap(NULL, 2UL * PAGE_SIZE, PROT_READ, MAP_PRIVATE, fd, 0);
        char c = m == MAP_FAILED ? 'f' : 'm';
        if (m != MAP_FAILED) {
            volatile uint8_t first = m[0]; /* one page faulted in: the mapping holds it */
            (void)first;
        }
        int bad = write(held[1], &c, 1) != 1;
        if (!bad && m != MAP_FAILED) {
            volatile uint8_t second = 0;
            bad = read(go[0], &c, 1) != 1;
            second = m[PAGE_SIZE]; /* the page the file lost: SIGBUS, and the handler leaves */
            (void)second;
            exit(3); /* it was mapped after all */
        }
        exit(bad ? 2 : 0);
    }
    close(held[1]);
    close(go[0]);
    char c = 0;
    int bad = read(held[0], &c, 1) != 1 || c != 'm';
    if (!bad) {
        int fd = open(path, O_WRONLY | O_TRUNC);
        bad = fd < 0;
        if (!bad) {
            close(fd);
        }
        bad = bad || write(go[1], "g", 1) != 1;
    }
    int st = -1;
    if (waitpid(mapper, &st, 0) != mapper) {
        bad = 1;
    }
    close(held[0]);
    close(go[1]);
    unlink(path);
    if (bad || st != 42) {
        printf("FAIL: cut_page_sigbus: the mapper ended with %d, and SIGBUS was to end it with 42\n",
               st);
        return 1;
    }
    puts("[t2test] PASS cut_page_sigbus");
    return 0;
}

/* --- ext2 reboot persistence helpers (driven by scripts/test_ext2.py) --- */
static const char *diskmap_path = "/disk/mmap_persist.bin";

static int test_diskmap(void) {
    if (fill_pattern_file(diskmap_path, 2UL * PAGE_SIZE) < 0) {
        return 1;
    }
    int fd = open(diskmap_path, O_RDWR);
    if (fd < 0) {
        printf("FAIL: open %s\n", diskmap_path);
        return 1;
    }
    uint8_t *m = mmap(NULL, 2UL * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        printf("FAIL: diskmap mmap\n");
        return 1;
    }
    m[100] = 0x5A;
    m[PAGE_SIZE + 200] = 0xA5;
    if (msync(m, 2UL * PAGE_SIZE, MS_SYNC) != 0) {
        printf("FAIL: diskmap msync\n");
        return 1;
    }
    munmap(m, 2UL * PAGE_SIZE);
    close(fd);
    puts("[t2test] PASS diskmap_written");
    return 0;
}

static int test_diskverify(void) {
    int fd = open(diskmap_path, O_RDONLY);
    if (fd < 0) {
        printf("FAIL: reopen %s\n", diskmap_path);
        return 1;
    }
    static uint8_t buf[2 * 4096];
    size_t got = 0;
    while (got < sizeof(buf)) {
        ssize_t n = read(fd, buf + got, sizeof(buf) - got);
        if (n <= 0) {
            break;
        }
        got += (size_t)n;
    }
    close(fd);
    if (got != sizeof(buf)) {
        printf("FAIL: diskverify short read (%lu)\n", (uint64_t)got);
        return 1;
    }
    for (size_t i = 0; i < sizeof(buf); i++) {
        uint8_t want = pattern_at(i);
        if (i == 100) {
            want = 0x5A;
        }
        if (i == PAGE_SIZE + 200) {
            want = 0xA5;
        }
        if (buf[i] != want) {
            printf("FAIL: diskverify byte %lu is 0x%02x want 0x%02x\n",
                   (uint64_t)i, buf[i], want);
            return 1;
        }
    }
    puts("[t2test] PASS diskmap_verified");
    return 0;
}

/* Concurrent ext2 truncate/unlink vs cold demand-page mmap fills on SMP:
 * tests that pagecache_get_page does not hold pc_lock across ext2_fill_page
 * (which inverted ext2_io_lock -> pc_lock in ext2_truncate/ext2_unlink). */
static int test_disksmp(void) {
    struct malix_stat st;
    if (stat("/disk/big.bin", &st) != 0 || st.size < 65536) {
        printf("FAIL: disksmp stat /disk/big.bin\n");
        return 1;
    }
    size_t map_len = (size_t)(st.size & ~(uint64_t)(PAGE_SIZE - 1));
    pid_t p1 = fork();
    if (p1 == 0) {
        for (int r = 0; r < 80; r++) {
            int fd = open("/disk/trunc_smp.tmp", O_CREAT | O_WRONLY | O_TRUNC);
            if (fd < 0) {
                exit(2);
            }
            write(fd, "x", 1);
            close(fd);
            unlink("/disk/trunc_smp.tmp");
        }
        exit(0);
    }
    pid_t p2 = fork();
    if (p2 == 0) {
        int fd = open("/disk/big.bin", O_RDONLY);
        if (fd < 0) {
            exit(3);
        }
        uint8_t *m = mmap(NULL, map_len, PROT_READ, MAP_PRIVATE, fd, 0);
        if (m == MAP_FAILED) {
            close(fd);
            exit(4);
        }
        volatile uint32_t sum = 0;
        for (size_t off = 0; off < map_len; off += PAGE_SIZE) {
            sum += m[off];
        }
        (void)sum;
        munmap(m, map_len);
        close(fd);
        exit(0);
    }
    int st1 = -1, st2 = -1;
    if (waitpid(p1, &st1, 0) != p1 || st1 != 0) {
        printf("FAIL: disksmp trunc child st=%d\n", st1);
        return 1;
    }
    if (waitpid(p2, &st2, 0) != p2 || st2 != 0) {
        printf("FAIL: disksmp mmap child st=%d\n", st2);
        return 1;
    }
    puts("[t2test] PASS disksmp");
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "diskmap") == 0) {
        return test_diskmap();
    }
    if (argc >= 2 && strcmp(argv[1], "diskverify") == 0) {
        return test_diskverify();
    }
    if (argc >= 2 && strcmp(argv[1], "disksmp") == 0) {
        return test_disksmp();
    }

    if (test_demand_mmap() != 0) return 1;
    if (test_demand_brk() != 0) return 1;
    if (test_stack_growth() != 0) return 1;
    if (test_shared_file_mmap() != 0) return 1;
    if (test_private_cow_mmap() != 0) return 1;
    if (test_msync_persist() != 0) return 1;
    if (test_madvise() != 0) return 1;
    if (test_fork_cow_lazy() != 0) return 1;
    if (test_rewrite_under_mapping() != 0) return 1;
    if (test_cut_page_sigbus() != 0) return 1;

    /* Remove the test files so their pinned page-cache pages are released
     * (keeps the before/after MemFree accounting clean for leak checks) */
    unlink(shared_path);
    unlink("/tmp/t2msync.bin");

    puts("[t2test] ALL PASS");
    return 0;
}
