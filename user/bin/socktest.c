#include "ulibc.h"
#include <malix/termios.h>

/* socktest: exercises the readiness and terminal surface a Malix desktop
 * needs -- poll() (pipes, ptys), named AF_UNIX sockets (bind_path /
 * connect_path, accept, blocking send), fcntl on those sockets
 * (O_NONBLOCK, descriptor flags, F_DUPFD) and the tty ioctls -- plus
 * /proc/cmdline.  One [pass] line per check; exits non-zero on any
 * failure so test scripts and self-hosting runs notice.  Written in the
 * C subset of the project's own compiler (declarations at block top). */

static int failures;

static void ok(const char *what) {
    printf("[pass] %s\n", what);
}

static void fail(const char *what) {
    printf("[fail] %s\n", what);
    failures++;
}

/* Payload for the socket data checks (static: 8 KiB is no stack array) */
static char payload[8192];

static int contains(const char *hay, const char *needle) {
    size_t nlen = strlen(needle);
    size_t i, j;
    for (i = 0; hay[i] != '\0'; i++) {
        j = 0;
        while (j < nlen && hay[i + j] == needle[j]) {
            j++;
        }
        if (j == nlen) {
            return 1;
        }
    }
    return 0;
}

static void test_poll_pipe(void) {
    int fds[2];
    struct pollfd pf;
    int r;
    if (pipe(fds) < 0) {
        fail("poll: pipe() failed");
        return;
    }
    pf.fd = fds[0];
    pf.events = POLLIN;
    pf.revents = 0;
    r = poll(&pf, 1, 150);
    if (r != 0) {
        fail("poll: empty pipe did not time out");
        close(fds[0]);
        close(fds[1]);
        return;
    }
    ok("poll: empty pipe times out with no revents");

    if (write(fds[1], "x", 1) != 1) {
        fail("poll: pipe write failed");
        close(fds[0]);
        close(fds[1]);
        return;
    }
    pf.revents = 0;
    r = poll(&pf, 1, 150);
    if (r == 1 && (pf.revents & POLLIN) != 0) {
        ok("poll: pipe reports POLLIN after the writer writes");
    } else {
        fail("poll: no POLLIN on pipe after write");
    }
    close(fds[0]);
    close(fds[1]);
}

static void test_poll_pty_master(void) {
    int m, ptn, r, nlen, v, plen;
    struct pollfd pf;
    char path[32];
    char num[8];
    int s;
    m = open("/dev/ptmx", O_RDWR);
    if (m < 0) {
        fail("poll: open /dev/ptmx failed");
        return;
    }
    pf.fd = m;
    pf.events = POLLIN;
    pf.revents = 0;
    r = poll(&pf, 1, 150);
    if (r != 0) {
        fail("poll: quiet pty master did not time out");
        close(m);
        return;
    }
    ok("poll: quiet pty master times out");

    ptn = -1;
    if (ioctl(m, TIOCGPTN, (uint64_t)(uintptr_t)&ptn) < 0 || ptn < 0) {
        fail("poll: TIOCGPTN failed");
        close(m);
        return;
    }
    strcpy(path, "/dev/pts/");
    nlen = 0;
    v = ptn;
    if (v == 0) {
        num[nlen] = '0';
        nlen++;
    }
    while (v > 0) {
        num[nlen] = (char)('0' + (v % 10));
        nlen++;
        v /= 10;
    }
    plen = (int)strlen(path);
    while (nlen > 0) {
        nlen--;
        path[plen] = num[nlen];
        plen++;
    }
    path[plen] = '\0';

    s = open(path, O_RDWR);
    if (s < 0) {
        fail("poll: open pty slave failed");
        close(m);
        return;
    }
    if (write(s, "hi\n", 3) != 3) {
        fail("poll: pty slave write failed");
        close(s);
        close(m);
        return;
    }
    pf.revents = 0;
    r = poll(&pf, 1, 150);
    if (r == 1 && (pf.revents & POLLIN) != 0) {
        ok("poll: pty master reports POLLIN after a slave write");
    } else {
        fail("poll: no POLLIN on pty master after slave write");
    }
    close(s);
    close(m);
}

/* The child of the blocking-send test: connect, idle long enough for the
 * parent to fill the ring and block, then drain everything */
static void blocking_send_child(void) {
    int c;
    char buf[1024];
    ssize_t total, n;
    c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (c < 0) {
        exit(2);
    }
    if (connect_path(c, "/tmp/sockblk") != 0) {
        exit(3);
    }
    msleep(400);
    total = 0;
    while (total < (ssize_t)(sizeof(payload) + 512)) {
        n = recv(c, buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        total += n;
    }
    close(c);
    exit(total == (ssize_t)(sizeof(payload) + 512) ? 0 : 1);
}

static void test_blocking_send(void) {
    int l, a, status;
    pid_t pid, w;
    int64_t t0, took;
    ssize_t n;
    l = socket(AF_UNIX, SOCK_STREAM, 0);
    if (l < 0) {
        fail("send: socket() failed");
        return;
    }
    if (bind_path(l, "/tmp/sockblk") != 0) {
        fail("send: bind_path failed");
        close(l);
        return;
    }
    if (listen(l, 2) != 0) {
        fail("send: listen failed");
        close(l);
        return;
    }
    pid = fork();
    if (pid < 0) {
        fail("send: fork failed");
        close(l);
        return;
    }
    if (pid == 0) {
        close(l);
        blocking_send_child();
    }

    a = accept(l, NULL, NULL);
    if (a < 0) {
        fail("send: accept failed");
        close(l);
        return;
    }
    memset(payload, 'A', sizeof(payload));
    /* Fill the peer's ring exactly (capacity 8 KiB) */
    if (send(a, payload, sizeof(payload)) != (ssize_t)sizeof(payload)) {
        fail("send: full-ring send failed");
        close(a);
        close(l);
        return;
    }
    /* Now a further send has no room: it must block until the peer reads */
    t0 = uptime_ms();
    n = send(a, payload, 512);
    took = uptime_ms() - t0;
    if (n == 512 && took >= 250) {
        ok("send: blocking unix send slept until the peer read");
    } else {
        printf("[fail] send: blocking send returned %ld after %ld ms\n",
               (long)n, (long)took);
        failures++;
    }
    close(a);
    close(l);
    status = 0;
    w = waitpid(pid, &status, 0);
    if (w == pid && status == 0) {
        ok("send: peer received every byte both ways");
    } else {
        printf("[fail] send: child status %d\n", status);
        failures++;
    }
}

static void test_named_sockets(void) {
    const char *path = "/tmp/socksrv";
    int l, c, a, c2, l2, l3, rc;
    struct pollfd pf;
    char buf[16];
    ssize_t n, n2;
    l = socket(AF_UNIX, SOCK_STREAM, 0);
    if (l < 0) {
        fail("unix: socket() failed");
        return;
    }
    if (bind_path(l, path) != 0) {
        fail("unix: bind_path failed");
        close(l);
        return;
    }
    if (listen(l, 4) != 0) {
        fail("unix: listen on a named socket failed");
        close(l);
        return;
    }

    pf.fd = l;
    pf.events = POLLIN;
    pf.revents = 0;
    if (poll(&pf, 1, 100) != 0) {
        fail("unix: listener reported POLLIN with no connection");
        close(l);
        return;
    }

    c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (c < 0) {
        fail("unix: client socket() failed");
        close(l);
        return;
    }
    if (connect_path(c, path) != 0) {
        fail("unix: connect_path failed");
        close(c);
        close(l);
        return;
    }
    pf.revents = 0;
    if (poll(&pf, 1, 100) != 1) {
        fail("unix: listener did not report POLLIN after connect");
        close(c);
        close(l);
        return;
    }
    ok("unix: bind_path + listen + connect_path, listener polls readable");

    a = accept(l, NULL, NULL);
    if (a < 0) {
        fail("unix: accept failed");
        close(c);
        close(l);
        return;
    }
    /* Readiness is the accept queue itself: once accept took the only
     * connection the listener is quiet again (a stale POLLIN would make a
     * server accept in a busy loop) */
    pf.revents = 0;
    if (poll(&pf, 1, 100) == 0) {
        ok("unix: the listener is no longer readable once accept took the connection");
    } else {
        fail("unix: listener still reports POLLIN after accept");
    }
    if (send(c, "ping", 4) != 4) {
        fail("unix: client send failed");
    } else {
        n = recv(a, buf, sizeof(buf));
        if (n == 4 && memcmp(buf, "ping", 4) == 0 &&
            send(a, "pong", 4) == 4) {
            n2 = recv(c, buf, sizeof(buf));
            if (n2 == 4 && memcmp(buf, "pong", 4) == 0) {
                ok("unix: data flows both ways after accept");
            } else {
                fail("unix: client recv mismatch");
            }
        } else {
            fail("unix: server recv/send mismatch");
        }
    }

    /* A connection to an unknown name is refused */
    c2 = socket(AF_UNIX, SOCK_STREAM, 0);
    rc = c2 >= 0 ? connect_path(c2, "/tmp/nowhere") : -1;
    if (rc == -ECONNREFUSED) {
        ok("unix: connect_path to an unknown name fails with ECONNREFUSED");
    } else {
        printf("[fail] unix: unknown-name connect gave %ld\n", (long)rc);
        failures++;
    }

    /* The name is held while the listener lives */
    l2 = socket(AF_UNIX, SOCK_STREAM, 0);
    rc = l2 >= 0 ? bind_path(l2, path) : -1;
    if (rc == -EADDRINUSE) {
        ok("unix: a second bind_path on the same name fails");
    } else {
        printf("[fail] unix: duplicate bind gave %ld\n", (long)rc);
        failures++;
    }

    /* Closing the writer makes the reader's next send fail with EPIPE */
    close(c);
    if (send(a, "x", 1) == -EPIPE) {
        ok("unix: send to a closed peer fails with EPIPE");
    } else {
        fail("unix: send to a closed peer did not give EPIPE");
    }

    /* ...and the reader sees the hang-up: POLLHUP at once and recv gives
     * EOF (polled non-blocking, so a kernel that never notices answers
     * EAGAIN instead of hanging this test) */
    fcntl(a, F_SETFL, fcntl(a, F_GETFL) | O_NONBLOCK);
    pf.fd = a;
    pf.events = POLLIN;
    pf.revents = 0;
    rc = poll(&pf, 1, 200);
    n = recv(a, buf, sizeof(buf));
    if (rc == 1 && (pf.revents & POLLHUP) && (pf.revents & POLLIN) && n == 0) {
        ok("unix: once the peer closed, poll reports POLLHUP and recv gives EOF");
    } else {
        printf("[fail] unix: closed peer: poll=%d revents=0x%x recv=%ld\n",
               rc, pf.revents, (long)n);
        failures++;
    }

    /* A listener that closes while a connection still waits for accept:
     * that client has to learn it too (l2 and c2 are idle from above) */
    if (bind_path(l2, "/tmp/sockorphan") == 0 && listen(l2, 2) == 0 &&
        connect_path(c2, "/tmp/sockorphan") == 0) {
        fcntl(c2, F_SETFL, fcntl(c2, F_GETFL) | O_NONBLOCK);
        close(l2);
        l2 = -1;
        pf.fd = c2;
        pf.revents = 0;
        rc = poll(&pf, 1, 200);
        n = recv(c2, buf, sizeof(buf));
        if (rc == 1 && (pf.revents & POLLHUP) && n == 0 &&
            send(c2, "x", 1) == -EPIPE) {
            ok("unix: a listener closing with an unaccepted connection hangs that client up");
        } else {
            printf("[fail] unix: abandoned connection: poll=%d revents=0x%x recv=%ld\n",
                   rc, pf.revents, (long)n);
            failures++;
        }
    } else {
        fail("unix: could not set up an unaccepted connection");
    }

    /* Closing the listener releases the name */
    close(l);
    l3 = socket(AF_UNIX, SOCK_STREAM, 0);
    if (l3 >= 0 && bind_path(l3, path) == 0) {
        ok("unix: the name is free again after close");
    } else {
        fail("unix: name not reusable after close");
    }
    if (c2 >= 0) {
        close(c2);
    }
    if (l2 >= 0) {
        close(l2);
    }
    close(a);
    close(l3);
}

/* fcntl on a unix socket: the desktop sends its clients events and must
 * never sleep on a client that stopped reading */
static void test_fcntl(void) {
    const char *path = "/tmp/sockfl";
    int l, c, a, d, e, rc, fl, bad;
    ssize_t n, total;
    struct pollfd pf;
    char buf[64];

    if (fcntl(99, F_GETFL) == -EBADF && fcntl(0, 12345) == -EINVAL) {
        ok("fcntl: a bad descriptor fails with EBADF, an unknown command with EINVAL");
    } else {
        fail("fcntl: bad descriptor or unknown command did not fail");
    }

    l = socket(AF_UNIX, SOCK_STREAM, 0);
    c = -1;
    a = -1;
    d = -1;
    e = -1;
    if (l < 0 || bind_path(l, path) != 0 || listen(l, 2) != 0) {
        fail("fcntl: listener setup failed");
        goto out;
    }
    c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (c < 0 || connect_path(c, path) != 0) {
        fail("fcntl: client setup failed");
        goto out;
    }
    a = accept(l, NULL, NULL);
    if (a < 0) {
        fail("fcntl: accept failed");
        goto out;
    }

    fl = fcntl(a, F_GETFL);
    if (fl >= 0 && (fl & O_NONBLOCK) == 0) {
        ok("fcntl: F_GETFL shows a socket blocking by default");
    } else {
        printf("[fail] fcntl: F_GETFL gave %d\n", fl);
        failures++;
    }

    /* The client's ring is 8 KiB: fill it, then there is no room left */
    memset(payload, 'B', sizeof(payload));
    if (send(a, payload, sizeof(payload)) != (ssize_t)sizeof(payload)) {
        fail("fcntl: filling the peer's ring failed");
        goto out;
    }
    rc = fcntl(a, F_SETFL, fl | O_NONBLOCK);
    n = send(a, "x", 1);
    if (rc == 0 && n == -EAGAIN && (fcntl(a, F_GETFL) & O_NONBLOCK) != 0) {
        ok("fcntl: F_SETFL O_NONBLOCK turns a send into a full ring into EAGAIN");
    } else {
        printf("[fail] fcntl: non-blocking send into a full ring: rc=%d n=%ld\n",
               rc, (long)n);
        failures++;
    }
    pf.fd = a;
    pf.events = POLLOUT;
    pf.revents = 0;
    if (poll(&pf, 1, 50) == 0) {
        ok("unix: a socket whose peer ring is full does not poll writable");
    } else {
        fail("unix: a full socket polled writable");
    }

    /* The client drains it: room again, writable again */
    total = 0;
    while (total < (ssize_t)sizeof(payload)) {
        n = recv(c, buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        total += n;
    }
    pf.revents = 0;
    if (total == (ssize_t)sizeof(payload) && poll(&pf, 1, 200) == 1 &&
        (pf.revents & POLLOUT) && send(a, "x", 1) == 1 &&
        recv(c, buf, sizeof(buf)) == 1 && buf[0] == 'x') {
        ok("fcntl: a non-blocking send goes through once the peer made room");
    } else {
        fail("fcntl: send did not recover after the peer read");
    }
    if (recv(a, buf, sizeof(buf)) == -EAGAIN) {
        ok("fcntl: a non-blocking recv on an empty socket gives EAGAIN");
    } else {
        fail("fcntl: non-blocking recv on an empty socket did not give EAGAIN");
    }

    rc = fcntl(a, F_SETFL, fcntl(a, F_GETFL) & ~O_NONBLOCK);
    if (rc == 0 && (fcntl(a, F_GETFL) & O_NONBLOCK) == 0) {
        ok("fcntl: F_SETFL clears O_NONBLOCK again");
    } else {
        fail("fcntl: clearing O_NONBLOCK failed");
    }

    /* F_DUPFD: the lowest free descriptor at or above the argument */
    d = fcntl(a, F_DUPFD, 20);
    if (d >= 20 && send(d, "y", 1) == 1 && recv(c, buf, sizeof(buf)) == 1 &&
        buf[0] == 'y') {
        ok("fcntl: F_DUPFD hands out the same socket under a new descriptor");
    } else {
        printf("[fail] fcntl: F_DUPFD gave %d\n", d);
        failures++;
    }
    if (fcntl(a, F_DUPFD, -1) == -EINVAL &&
        fcntl(a, F_DUPFD, 1000000) == -EINVAL) {
        ok("fcntl: F_DUPFD rejects an out-of-range descriptor");
    } else {
        fail("fcntl: F_DUPFD took an out-of-range descriptor");
    }

    /* Descriptor flags belong to the descriptor, not the open file */
    bad = 0;
    if (fcntl(d, F_SETFD, FD_CLOEXEC) != 0 || fcntl(d, F_GETFD) != FD_CLOEXEC) {
        bad = 1;
    }
    if (fcntl(a, F_GETFD) != 0) {
        bad = 1; /* the other descriptor of the same open file */
    }
    e = fcntl(d, F_DUPFD, 20);
    if (e < 20 || fcntl(e, F_GETFD) != 0) {
        bad = 1; /* a duplicate starts without FD_CLOEXEC */
    }
    if (fcntl(d, F_SETFD, 0) == 0 && fcntl(d, F_GETFD) != 0) {
        bad = 1;
    }
    if (!bad) {
        ok("fcntl: F_SETFD and F_GETFD keep FD_CLOEXEC per descriptor");
    } else {
        fail("fcntl: FD_CLOEXEC did not stay with its descriptor");
    }

out:
    if (e >= 0) {
        close(e);
    }
    if (d >= 0) {
        close(d);
    }
    if (a >= 0) {
        close(a);
    }
    if (c >= 0) {
        close(c);
    }
    if (l >= 0) {
        close(l);
    }
}

static void test_tty_ioctls(void) {
    int m, ptn;
    struct winsize ws, ws2;
    struct termios t, t2, tc;
    unsigned int old_lflag;
    m = open("/dev/ptmx", O_RDWR);
    if (m < 0) {
        fail("ioctl: open /dev/ptmx failed");
        return;
    }
    ptn = -1;
    if (ioctl(m, TIOCGPTN, (uint64_t)(uintptr_t)&ptn) == 0 && ptn >= 0) {
        ok("ioctl: TIOCGPTN reports the pty number");
    } else {
        fail("ioctl: TIOCGPTN failed");
        close(m);
        return;
    }

    ws.row = 24;
    ws.col = 80;
    ws.xpixel = 0;
    ws.ypixel = 0;
    if (ioctl(m, TIOCSWINSZ, (uint64_t)(uintptr_t)&ws) == 0 &&
        ioctl(m, TIOCGWINSZ, (uint64_t)(uintptr_t)&ws2) == 0 &&
        ws2.row == 24 && ws2.col == 80) {
        ok("ioctl: TIOCSWINSZ then TIOCGWINSZ round-trip");
    } else {
        fail("ioctl: winsize round-trip failed");
    }

    if (ioctl(m, TCGETS, (uint64_t)(uintptr_t)&t) == 0) {
        ok("ioctl: TCGETS reads the terminal attributes");
    } else {
        fail("ioctl: TCGETS failed");
        close(m);
        return;
    }

    old_lflag = t.c_lflag;
    t.c_lflag = old_lflag | (unsigned int)ECHOK;
    if (ioctl(m, TCSETS, (uint64_t)(uintptr_t)&t) == 0 &&
        ioctl(m, TCGETS, (uint64_t)(uintptr_t)&t2) == 0 &&
        t2.c_lflag == t.c_lflag) {
        ok("ioctl: TCSETS replaces the terminal attributes");
    } else {
        fail("ioctl: TCSETS round-trip failed");
    }

    /* The console behind stdin answers too (Malix ABI dispatch) */
    if (ioctl(STDIN_FILENO, TCGETS, (uint64_t)(uintptr_t)&tc) == 0) {
        ok("ioctl: TCGETS works on the console through the Malix ABI");
    } else {
        fail("ioctl: TCGETS on the console failed");
    }
    close(m);
}

static void test_proc_cmdline(void) {
    int fd;
    char buf[256];
    ssize_t n;
    fd = open("/proc/cmdline", O_RDONLY);
    if (fd < 0) {
        fail("cmdline: /proc/cmdline missing");
        return;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n < 0) {
        fail("cmdline: read failed");
        return;
    }
    buf[n] = '\0';
    /* The test boots with `sockpoll desktop`; the token must arrive here */
    if (contains(buf, "sockpoll")) {
        printf("[pass] /proc/cmdline carries the boot arguments: \"%s\"\n", buf);
    } else {
        printf("[fail] cmdline: 'sockpoll' not in \"%s\"\n", buf);
        failures++;
    }
}

int main(void) {
    test_poll_pipe();
    test_poll_pty_master();
    test_named_sockets();
    test_blocking_send();
    test_fcntl();
    test_tty_ioctls();
    test_proc_cmdline();

    if (failures == 0) {
        printf("[socktest] all checks passed\n");
        return 0;
    }
    printf("[socktest] %d check(s) failed\n", failures);
    return 1;
}
